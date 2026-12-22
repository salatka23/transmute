#include "win64/media/ds_file.hpp"
#include "win64/media/ds_track.hpp"

#include <algorithm>
#include <cstring>

// The filters that take files apart: AVI, WAVE and MPEG-1.
namespace transmute::win64::media::ds {

// ---- Streaming pins ----------------------------------------------------

void StreamingPin::launch(Context& x) {
    auto run = std::make_shared<Run>();
    run_ = run;
    segment = {current, stop, rate};
    const auto self = std::static_pointer_cast<StreamingPin>(shared_from_this());
    thread_ = x.spawn([self, run](Context& c) {
        self->deliver_segment(c, self->segment);
        if (!run->cancelled) self->stream(c, *run);
        if (!run->cancelled) self->deliver_end(c);
    });
}

void StreamingPin::halt(Context& x) {
    if (run_) run_->cancelled = true;
    run_.reset();
    if (const auto t = std::exchange(thread_, 0)) {
        x.wait(t, infinite);
        x.close(t);
    }
}

Dword StreamingPin::activate(Context& x) {
    if (const auto hr = OutputPin::activate(x); failed(hr)) return hr;
    launch(x);
    return s_ok;
}

void StreamingPin::deactivate(Context& x) {
    if (run_) run_->cancelled = true;
    OutputPin::deactivate(x);
    halt(x);
}

Dword StreamingPin::seek(Context& x, Dword flags) {
    if (!run_) return s_ok;
    const auto run = run_;
    run->cancelled = true;
    if (flags & position_no_flush) {
        halt(x);
    } else {
        deliver_begin_flush(x);
        halt(x);
        deliver_end_flush(x);
    }
    if (filter().state != State::stopped && !run_) launch(x);
    return s_ok;
}

Dword StreamingPin::rate_changed(Context& x) { return seek(x, 0); }

namespace {

// ---- Streams of a file -------------------------------------------------

// Pictures, or anything else with a chunk for each unit of time.
struct ChunkTrack : Track {
    avi::Stream s;
    Time time_of(std::size_t chunk) const {
        return Time(static_cast<unsigned __int128>(chunk + s.header.start) * second * s.header.scale / s.header.rate);
    }
    struct Walk : Cursor {
        const ChunkTrack& t;
        std::size_t at;
        Walk(const ChunkTrack& track, std::size_t first) : t(track), at(first) {}
        bool next(const avi::ReadAt& in, Piece& out) override {
            // An empty chunk repeats the picture before it.
            while (at < t.s.chunks.size() && !t.s.chunks[at].size) ++at;
            if (at >= t.s.chunks.size()) return false;
            const auto& c = t.s.chunks[at];
            out.data.resize(c.size);
            out.data.resize(in(c.offset, out.data));
            out.start = t.time_of(at), out.stop = t.time_of(at + 1);
            out.first = std::int64_t(at), out.last = out.first + 1;
            out.sync = c.key;
            ++at;
            return true;
        }
    };
    std::unique_ptr<Cursor> from(Time time) const override {
        std::size_t begin = 0;
        for (std::size_t i = 0; i < s.chunks.size() && time_of(i) <= time; ++i) if (s.chunks[i].key) begin = i;
        return std::make_unique<Walk>(*this, begin);
    }
};

// Sound in blocks of equal size, in one or many chunks.
struct BlockTrack : Track {
    avi::Stream s;
    Dword block{1};
    double rate{}; // blocks a second
    std::uint64_t blocks{};
    Time time_of(std::uint64_t b) const { return Time(double(b + s.header.start) * double(second) / rate + 0.5); }
    struct Walk : Cursor {
        const BlockTrack& t;
        std::uint64_t at;
        Walk(const BlockTrack& track, std::uint64_t first) : t(track), at(first) {}
        bool next(const avi::ReadAt& in, Piece& out) override {
            if (at >= t.blocks) return false;
            const auto chunk = t.s.chunk_of(at);
            const auto& c = t.s.chunks[chunk];
            const auto skipped = (at - t.s.starts[chunk]) * t.block;
            out.data.resize(std::min<std::uint64_t>(t.largest, c.size - std::min<std::uint64_t>(c.size, skipped)));
            if (out.data.empty()) return false;
            out.data.resize(in(c.offset + skipped, out.data));
            const auto n = (out.data.size() + t.block - 1) / t.block;
            if (!n) return false;
            out.start = t.time_of(at), out.stop = t.time_of(at + n);
            out.first = std::int64_t(at), out.last = std::int64_t(at + n);
            at += n;
            return true;
        }
    };
    std::unique_ptr<Cursor> from(Time time) const override {
        const auto b = std::uint64_t(std::max(0.0, double(time) * rate / double(second) - s.header.start + 1e-6));
        return std::make_unique<Walk>(*this, std::min(b, blocks));
    }
};

// ---- Filters -----------------------------------------------------------

avi::ReadAt read_through(Context& x, Va reader) {
    return [&x, reader](std::uint64_t at, std::span<Byte> out) -> std::size_t {
        // S_FALSE does not say how much there was.
        Scratch cell(x, 16);
        x.invoke(reader, 8, cell, cell + 8);
        const auto size = x.memory.read<std::uint64_t>(cell);
        const auto n = std::min<std::uint64_t>(out.size(), size - std::min(size, at));
        if (!n) return 0;
        Scratch data(x, n);
        if (failed(Dword(x.invoke(reader, 7, at, n, data)))) return 0;
        x.memory.read(data, out.data(), n);
        return n;
    };
}

struct Splitter;
struct TrackPin : StreamingPin {
    std::shared_ptr<Track> track;
    Ptr reader;
    TrackPin(std::u16string n, std::shared_ptr<Track> t) : StreamingPin(std::move(n)), track(std::move(t)) { duration = stop = track->duration; }

    std::vector<const Interface*> interfaces() const override;
    std::optional<double> unit(const Guid& f) const override {
        if (track->count_unit && f == track->count_format) return track->count_unit;
        return Seeking::unit(f);
    }
    std::vector<Format> formats(Context&) override { return track->formats; }
    Dword accept(Context&, const Format& f) override {
        return std::ranges::any_of(track->formats, [&](const Format& own) { return own.major == f.major && own.sub == f.sub && own.kind == f.kind && own.block == f.block; })
                   ? s_ok : s_false;
    }
    void buffers(Properties& p) override {
        p.count = std::max(p.count, Long(1 + track->spare));
        p.size = std::max(p.size, Long(track->largest));
    }
    void stream(Context& x, const Run& run) override {
        const auto keep = Ptr::add(x, reader.get());
        const auto in = read_through(x, reader.get());
        const auto cursor = track->from(segment.start);
        Piece p;
        for (bool first = true; !run.cancelled && cursor->next(in, p) && !run.cancelled; first = false) {
            if (p.start >= segment.stop) break;
            SampleInfo i;
            if (p.timed) {
                i.start = sample_time(p.start), i.stop = sample_time(std::min(p.stop, segment.stop));
                i.media_start = p.first, i.media_stop = p.last;
            }
            i.sync = p.sync, i.gap = first, i.preroll = p.stop <= segment.start;
            if (deliver(x, p.data, i) != s_ok) {
                // Whoever refuses more has had enough of this segment.
                break;
            }
        }
    }
};

struct SplitterInput : InputPin {
    using InputPin::InputPin;
    std::vector<const Interface*> interfaces() const override;
    // The splitter fetches its data.
    Dword ready(Context&) override { return e_unexpected; }
    Dword accept(Context&, const Format& f) override;
    std::vector<Format> formats(Context&) override;
    Dword joined(Context& x) override;
    void parted(Context& x) override;
    Va EndOfStream(Context&) override { return s_ok; }
    Va BeginFlush(Context&) override { return s_ok; }
    Va EndFlush(Context&) override { return s_ok; }
protected:
    Dword receive_connection(Context& x, Va other, const Format& f) override {
        if (accept(x, f) != s_ok) return e_type_not_accepted;
        peer = Ptr::add(x, other);
        format = f;
        const auto hr = joined(x);
        if (!failed(hr)) return s_ok;
        parted(x);
        drop_peer(x);
        return hr;
    }
};

struct Splitter : Filter {
    struct Kind {
        Guid id;
        std::u16string_view input;
        std::vector<Guid> streams;
        bool mpeg; // the splitter for MPEG has more interfaces and tells the types it takes
        bool input_last; // among the pins
        bool segments;
        Tracks (*open)(const avi::ReadAt& in, std::uint64_t size);
    };
    const Kind& kind;
    explicit Splitter(const Kind& k) : kind(k) { class_id = k.id; }

    Dword load(Context& x, Va source) {
        Ptr reader;
        if (failed(x.query(source, iid_async_reader, reader))) return e_type_not_accepted;
        Scratch cell(x, 16);
        x.invoke(reader.get(), 8, cell, cell + 8);
        const auto found = kind.open(read_through(x, reader.get()), x.memory.read<std::uint64_t>(cell));
        // A list of types may go on to one that suits.
        if (found.empty()) return kind.mpeg ? e_type_not_accepted : e_invalid_format;
        for (const auto& [n, track] : found) {
            auto pin = add_pin<TrackPin>(x, n, track);
            pin->reader = Ptr::add(x, reader.get());
            if (kind.segments) pin->capabilities |= seek_segments;
        }
        if (kind.input_last) std::ranges::rotate(pins, pins.begin() + 1);
        return s_ok;
    }
    static std::ptrdiff_t input_at(const std::vector<std::shared_ptr<Pin>>& list) {
        return std::ranges::find(list, false, &Pin::output) - list.begin();
    }
    std::vector<TrackPin*> outputs() const {
        std::vector<TrackPin*> out;
        for (const auto& p : pins) if (p->output) out.push_back(static_cast<TrackPin*>(p.get()));
        return out;
    }

    std::vector<const Interface*> interfaces() const override;
    Va Count(Context& x) { return x.put(1, Dword(outputs().size())) ? s_ok : e_pointer; }
    Va Info(Context& x) {
        const auto list = outputs();
        if (x.u32(1) >= list.size()) return s_false;
        auto& pin = *list[x.u32(1)];
        const auto code = pin.track->code;
        if (x.arg(2)) x.put(2, (pin.connected() ? pin.format : pin.track->formats.front()).allocate(x));
        x.put(3, Dword{1}); // AMSTREAMSELECTINFO_ENABLED
        x.put(4, Dword{});
        x.put(5, Dword(code >> 5 == 6)); // pictures and sound are chosen from apart
        if (x.arg(6)) {
            constexpr std::u16string_view digits = u"0123456789ABCDEF";
            std::u16string n = u"Stream(";
            n += digits[code >> 4], n += digits[code & 15], n += u')';
            x.put(6, x.task_string(n));
        }
        if (x.arg(7)) pin.query(x, iid_unknown, x.arg(7));
        x.put(8, Va{});
        return s_ok;
    }
    // Streams beyond the first of each kind are not offered, so there is nothing to switch to.
    Va Enable(Context& x) {
        if (std::size_t(x.i32(1)) >= outputs().size()) return e_invalid_arg;
        return x.u32(2) == 1 || x.u32(2) == 2 ? s_ok : e_not_impl;
    }
    void unload(Context& x) {
        auto gone = std::move(pins);
        pins.clear();
        pins.push_back(gone[input_at(gone)]);
        gone.erase(gone.begin() + input_at(gone));
        for (const auto& g : gone) {
            auto& pin = static_cast<TrackPin&>(*g);
            pin.reader.reset();
            if (!pin.connected()) continue;
            const auto other = Ptr::add(x, pin.peer.get());
            pin.parted(x);
            pin.drop_peer(x);
            x.invoke(other.get(), 5);
        }
    }
};

Dword SplitterInput::accept(Context&, const Format& f) {
    const auto& [_, input, streams, mpeg, last, segments, open] = static_cast<Splitter&>(filter()).kind;
    if (mpeg && (f.kind == format_none || f.kind == format_video)) return s_false;
    return f.major == major_stream && std::ranges::find(streams, f.sub) != streams.end() ? s_ok : s_false;
}
std::vector<Format> SplitterInput::formats(Context&) {
    const auto& kind = static_cast<Splitter&>(filter()).kind;
    std::vector<Format> out;
    if (kind.mpeg) for (const auto& s : kind.streams) {
        Format f;
        f.major = major_stream, f.sub = s, f.temporal = 1;
        out.push_back(f);
    }
    return out;
}
Dword SplitterInput::joined(Context& x) { return static_cast<Splitter&>(filter()).load(x, peer.get()); }
void SplitterInput::parted(Context& x) {
    static_cast<Splitter&>(filter()).unload(x);
    InputPin::parted(x);
}

constexpr Method select_methods[] = {MEDIA_METHOD(Splitter, Count), MEDIA_METHOD(Splitter, Info), MEDIA_METHOD(Splitter, Enable)};
constexpr Interface select_type{"IAMStreamSelect", guid(0xc1960960, 0x17f5, 0x11d1, {0xab, 0xe1, 0x00, 0xa0, 0xc9, 0x05, 0xf3, 0x75}), nullptr, select_methods};

std::vector<const Interface*> SplitterInput::interfaces() const {
    if (static_cast<Splitter&>(filter()).kind.mpeg) return InputPin::interfaces();
    return {&pin_type};
}
std::vector<const Interface*> TrackPin::interfaces() const {
    if (static_cast<Splitter&>(filter()).kind.mpeg) return {&pin_type, &quality_type, &seeking_type};
    return StreamingPin::interfaces();
}
std::vector<const Interface*> Splitter::interfaces() const {
    if (kind.mpeg) return {&filter_type, &select_type};
    return Filter::interfaces();
}

std::shared_ptr<Track> sound_track(avi::Stream s) {
    const auto wave = Wave::parse(s.format);
    if (!wave.align || !wave.rate || !wave.channels) return {};
    auto t = std::make_shared<BlockTrack>();
    t->block = std::max<Dword>(1, s.header.sample_size ? s.header.sample_size : wave.align);
    t->rate = s.header.rate && s.header.scale ? double(s.header.rate) / s.header.scale
                                              : double(wave.average ? wave.average : wave.rate * wave.align) / t->block;
    t->blocks = s.samples();
    // An eighth of a second at a time.
    t->largest = std::max<Dword>(t->block, Dword(t->rate / 8) * t->block);
    t->s = std::move(s);
    t->duration = t->time_of(t->blocks) - t->time_of(0);
    auto f = sound_format(wave);
    f.block = t->s.format; // as it is in the file
    if (f.block.size() < 18) f.block.resize(18);
    f.fixed = 1;
    t->formats = {std::move(f)};
    t->count_format = time_samples;
    t->count_unit = double(second) / wave.rate;
    return t;
}

std::shared_ptr<Track> picture_track(avi::Stream s) {
    if (s.format.size() < sizeof(BitmapHeader)) return {};
    auto t = std::make_shared<ChunkTrack>();
    VideoFormat v;
    std::memcpy(&v.bitmap, s.format.data(), sizeof v.bitmap);
    v.tail.assign(s.format.begin() + sizeof v.bitmap, s.format.end());
    if (!sane(v.bitmap)) return {};
    if (!v.bitmap.image_size && v.bitmap.compression == bi_rgb) v.bitmap.image_size = Dword(image_bytes(v.bitmap));
    v.frame_time = Time(static_cast<unsigned __int128>(second) * s.header.scale / s.header.rate);
    Format f;
    f.major = major_video;
    f.sub = bitmap_subtype(v.bitmap, v.tail);
    f.kind = format_video;
    f.fixed = 0;
    f.temporal = !std::ranges::all_of(s.chunks, &avi::Chunk::key);
    f.block = v.block();
    t->formats = {f};
    if (f.sub == rgb32) { // whether the fourth byte means anything is not known
        f.sub = argb32;
        t->formats.insert(t->formats.begin(), std::move(f));
    }
    for (const auto& c : s.chunks) t->largest = std::max(t->largest, c.size);
    t->largest = std::max<Dword>(t->largest, 1);
    t->s = std::move(s);
    t->duration = t->time_of(t->s.chunks.size());
    t->count_format = time_frames;
    t->count_unit = double(v.frame_time);
    return t;
}

Tracks open_avi(const avi::ReadAt& in, std::uint64_t size) {
    avi::File file;
    if (!file.read(in, size)) return {};
    Tracks out;
    for (std::size_t i = 0; i < file.streams.size(); ++i) {
        auto& s = file.streams[i];
        if (!s.header.rate || !s.header.scale) continue;
        std::shared_ptr<Track> t;
        if (s.header.type == avi::type_video) t = picture_track(std::move(s));
        else if (s.header.type == avi::type_audio) {
            const auto wave = Wave::parse(s.format);
            if (s.header.sample_size) {
                t = sound_track(std::move(s));
            } else {
                // Sound of a variable rate has a chunk for each unit of time.
                auto c = std::make_shared<ChunkTrack>();
                c->formats = {sound_format(wave)};
                for (const auto& chunk : s.chunks) c->largest = std::max(c->largest, chunk.size);
                c->largest = std::max<Dword>(c->largest, 1);
                for (auto& chunk : s.chunks) chunk.key = true;
                c->s = std::move(s);
                c->duration = c->time_of(c->s.chunks.size());
                t = std::move(c);
            }
        }
        if (!t) continue;
        std::u16string n = u"Stream ";
        n += char16_t(u'0' + i / 10 % 10), n += char16_t(u'0' + i % 10);
        out.emplace_back(std::move(n), std::move(t));
    }
    return out;
}

Tracks open_wave(const avi::ReadAt& in, std::uint64_t size) {
    avi::Stream s;
    if (!avi::read_wave(in, size, s) || s.chunks.empty()) return {};
    s.header.start = 0;
    auto t = sound_track(std::move(s));
    if (!t) return {};
    return {{u"output", std::move(t)}};
}

const Splitter::Kind& avi_kind() {
    static const Splitter::Kind k{class_avi_splitter, u"input pin", {stream_avi}, false, true, false, open_avi};
    return k;
}
const Splitter::Kind& wave_kind() {
    static const Splitter::Kind k{class_wave_parser, u"input pin", {stream_wave, stream_au, stream_aiff}, false, true, true, open_wave};
    return k;
}
const Splitter::Kind& mpeg_kind() {
    static const Splitter::Kind k{class_mpeg1_splitter, u"Input", {stream_mpeg1_system, stream_mpeg1_video_cd, stream_mpeg1_video, stream_mpeg1_audio}, true,
                                  false, false, open_mpeg};
    return k;
}
template<const Splitter::Kind& (*K)()> std::shared_ptr<Object> make_splitter(Context& x) {
    auto f = x.core.make<Splitter>(K());
    f->template add_pin<SplitterInput>(x, std::u16string(K().input));
    return f;
}

} // namespace

std::span<const Class> ds_split_classes() {
    static constexpr Class classes[] = {
        {class_avi_splitter, make_splitter<avi_kind>}, {class_wave_parser, make_splitter<wave_kind>}, {class_mpeg1_splitter, make_splitter<mpeg_kind>}};
    return classes;
}

} // namespace transmute::win64::media::ds
