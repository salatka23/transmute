#include "win64/media/mf_sink.hpp"

#include <algorithm>

namespace transmute::win64::media::mf {

// ---- The sink ----------------------------------------------------------

void MediaSink::closing(Context& x) {
    shutting(x);
    for (const auto& s : std::exchange(streams, {})) x.core.release(x, *s);
    clock.reset();
    dispose(x);
}
void MediaSink::append(const std::shared_ptr<StreamSink>& stream, Dword id, Ptr type) {
    stream->sink = std::static_pointer_cast<MediaSink>(shared_from_this());
    stream->id = id;
    stream->type = std::move(type);
    streams.push_back(stream);
}
StreamSink* MediaSink::stream(Dword id) const {
    const auto it = std::ranges::find(streams, id, [](const auto& s) { return s->id; });
    return it == streams.end() ? nullptr : it->get();
}

namespace {
Va give_stream(Context& x, unsigned out, StreamSink& stream) {
    stream.add_ref();
    x.put(out, stream.pointer(stream_sink_type));
    return s_ok;
}
} // namespace

Va MediaSink::GetCharacteristics(Context& x) {
    if (down()) return e_shutdown;
    return x.put(1, characteristics()) ? s_ok : e_pointer;
}
Va MediaSink::AddStreamSink(Context& x) {
    x.put(3, Va{});
    if (down()) return e_shutdown;
    std::shared_ptr<StreamSink> made;
    if (const auto hr = add_stream(x, x.u32(1), x.arg(2), made); failed(hr)) return hr;
    return x.arg(3) ? give_stream(x, 3, *made) : Va{s_ok};
}
Va MediaSink::RemoveStreamSink(Context& x) { return down() ? e_shutdown : remove_stream(x, x.u32(1)); }
Va MediaSink::GetStreamSinkCount(Context& x) {
    if (down() && !(pointer_first() && !x.arg(1))) return e_shutdown;
    return x.put(1, Dword(streams.size())) ? s_ok : e_pointer;
}
Va MediaSink::GetStreamSinkByIndex(Context& x) {
    if (down()) return e_shutdown;
    if (!x.arg(2)) return e_pointer;
    return x.u32(1) < streams.size() ? give_stream(x, 2, *streams[x.u32(1)]) : Va{e_index};
}
Va MediaSink::GetStreamSinkById(Context& x) {
    if (down()) return e_shutdown;
    if (!x.arg(2)) return e_pointer;
    auto* s = stream(x.u32(1));
    return s ? give_stream(x, 2, *s) : Va{e_stream_number};
}
Va MediaSink::SetPresentationClock(Context& x) {
    if (down()) return e_shutdown;
    const auto own = pointer(clock_sink_type);
    if (const auto before = std::exchange(clock, Ptr::add(x, x.arg(1)))) x.invoke(before.get(), 12, own); // RemoveClockStateSink
    if (const auto hr = clock_set(x); failed(hr)) return clock.reset(), hr;
    return clock ? Va{Dword(x.invoke(clock.get(), 11, own))} : Va{s_ok};                                 // AddClockStateSink
}
Va MediaSink::GetPresentationClock(Context& x) {
    if (down() && !(pointer_first() && !x.arg(1))) return e_shutdown;
    if (!x.arg(1)) return e_pointer;
    x.put(1, Va{});
    if (!clock) return e_no_clock;
    x.add_ref(clock.get());
    x.put(1, clock.get());
    return s_ok;
}
Va MediaSink::Shutdown(Context& x) {
    if (down()) return e_shutdown;
    if (const auto before = std::move(clock)) x.invoke(before.get(), 12, pointer(clock_sink_type));
    shutting(x);
    shut_down(x, false);
    for (const auto& s : std::exchange(streams, {})) {
        s->removed = !s->outlives_sink;
        s->shut_down(x, false);
        x.core.release(x, *s);
    }
    return s_ok;
}

Va MediaSink::move(Context& x, ClockState next, Dword event, Time position) {
    if (down()) return e_shutdown;
    if (const auto hr = permits(next); failed(hr)) return hr;
    const auto before = std::exchange(state, next);
    changed(x, before, position);
    for (const auto list = streams; const auto& s : list) {
        s->changed(x, before, position);
        s->queue(x, event);
        if (next == ClockState::running)
            for (auto n = s->requests_at_start(); n--;) s->queue(x, me_sink_request);
    }
    return s_ok;
}
Va MediaSink::OnClockStart(Context& x) { return move(x, ClockState::running, me_sink_started, Time(x.arg(2))); }
Va MediaSink::OnClockStop(Context& x) { return move(x, ClockState::stopped, me_sink_stopped, 0); }
Va MediaSink::OnClockPause(Context& x) { return move(x, ClockState::paused, me_sink_paused, 0); }
Va MediaSink::OnClockRestart(Context& x) { return move(x, ClockState::running, me_sink_started, current_position); }
Va MediaSink::OnClockSetRate(Context& x) {
    if (down()) return e_shutdown;
    rate_changed(x, x.call.fp<float>(2));
    for (const auto list = streams; const auto& s : list) s->queue(x, me_sink_rate_changed);
    return s_ok;
}

constexpr Method media_sink_methods[] = {
    MEDIA_METHOD(MediaSink, GetCharacteristics), MEDIA_METHOD(MediaSink, AddStreamSink), MEDIA_METHOD(MediaSink, RemoveStreamSink),
    MEDIA_METHOD(MediaSink, GetStreamSinkCount), MEDIA_METHOD(MediaSink, GetStreamSinkByIndex), MEDIA_METHOD(MediaSink, GetStreamSinkById),
    MEDIA_METHOD(MediaSink, SetPresentationClock), MEDIA_METHOD(MediaSink, GetPresentationClock), MEDIA_METHOD(MediaSink, Shutdown),
};
constexpr Interface media_sink_type{"IMFMediaSink", iid_media_sink, nullptr, media_sink_methods};
constexpr Method clock_sink_methods[] = {
    MEDIA_METHOD(MediaSink, OnClockStart), MEDIA_METHOD(MediaSink, OnClockStop), MEDIA_METHOD(MediaSink, OnClockPause),
    MEDIA_METHOD(MediaSink, OnClockRestart), MEDIA_METHOD(MediaSink, OnClockSetRate),
};
constexpr Interface clock_sink_type{"IMFClockStateSink", iid_clock_sink, nullptr, clock_sink_methods};

// ---- Its streams -------------------------------------------------------

Va StreamSink::GetMediaSink(Context& x) {
    const auto owner = sink.lock();
    if (removed || !owner) return e_sink_removed;
    if (!x.arg(1)) return e_pointer;
    owner->add_ref();
    x.put(1, owner->pointer(media_sink_type));
    return s_ok;
}
Va StreamSink::GetIdentifier(Context& x) {
    if (removed) return e_sink_removed;
    return x.put(1, id) ? s_ok : e_pointer;
}
Va StreamSink::GetMediaTypeHandler(Context& x) {
    if (!x.arg(1)) return e_pointer;
    if (removed) return e_sink_removed;
    add_ref();
    x.put(1, Object::pointer(sink_handler_type));
    return s_ok;
}
Dword StreamSink::accepts(Context& x, Va media_type) {
    if (!type) return e_media_type;
    const auto a = read_items(x, type.get()), b = read_items(x, media_type);
    return a.id(mt_major_type) == b.id(mt_major_type) && a.id(mt_subtype) == b.id(mt_subtype) ? Dword(s_ok) : e_media_type;
}
Va StreamSink::IsMediaTypeSupported(Context& x) {
    if (removed) return e_sink_removed;
    x.put(2, Va{});
    return x.arg(1) ? accepts(x, x.arg(1)) : e_pointer;
}
Va StreamSink::GetMediaTypeCount(Context& x) {
    if (!x.arg(1)) return e_pointer;
    if (removed) return e_sink_removed;
    x.put(1, Dword(1));
    return s_ok;
}
Va StreamSink::GetMediaTypeByIndex(Context& x) {
    if (!x.arg(2)) return e_pointer;
    if (removed) return e_sink_removed;
    if (x.u32(1) || !type) return e_no_more_types;
    x.add_ref(type.get());
    x.put(2, type.get());
    return s_ok;
}
Va StreamSink::SetCurrentMediaType(Context& x) {
    if (!x.arg(1)) return e_pointer;
    if (removed) return e_sink_removed;
    if (const auto hr = accepts(x, x.arg(1)); failed(hr)) return hr;
    type = Ptr::add(x, x.arg(1));
    return type_set(x);
}
Va StreamSink::GetCurrentMediaType(Context& x) {
    if (!x.arg(1)) return e_pointer;
    if (removed) return e_sink_removed;
    if (!type) return e_not_initialized;
    x.add_ref(type.get());
    x.put(1, type.get());
    return s_ok;
}
Va StreamSink::GetMajorType(Context& x) {
    if (!x.arg(1)) return e_pointer;
    if (removed) return e_sink_removed;
    if (!type) return e_not_initialized;
    const auto major = read_items(x, type.get()).id(mt_major_type);
    return major && x.put(1, *major) ? s_ok : e_no_attribute;
}

constexpr Method stream_sink_methods[] = {
    MEDIA_METHOD(StreamSink, GetMediaSink), MEDIA_METHOD(StreamSink, GetIdentifier), MEDIA_METHOD(StreamSink, GetMediaTypeHandler),
    MEDIA_METHOD(StreamSink, ProcessSample), MEDIA_METHOD(StreamSink, PlaceMarker), MEDIA_METHOD(StreamSink, Flush),
};
constexpr Interface stream_sink_type{"IMFStreamSink", iid_stream_sink, &event_generator_type, stream_sink_methods};
constexpr Method sink_handler_methods[] = {
    MEDIA_METHOD(StreamSink, IsMediaTypeSupported), MEDIA_METHOD(StreamSink, GetMediaTypeCount), MEDIA_METHOD(StreamSink, GetMediaTypeByIndex),
    MEDIA_METHOD(StreamSink, SetCurrentMediaType), MEDIA_METHOD(StreamSink, GetCurrentMediaType), MEDIA_METHOD(StreamSink, GetMajorType),
};
constexpr Interface sink_handler_type{"IMFMediaTypeHandler.Sink", iid_type_handler, nullptr, sink_handler_methods};

// ---- Files -------------------------------------------------------------

namespace {

constexpr Dword fixed_streams = 1, rateless = 4; // MEDIASINK_FIXED_STREAMS, MEDIASINK_RATELESS

struct FileSink : MediaSink {
    FileKind kind{};
    Ptr bytes;
    std::unique_ptr<Muxer> muxer;
    Dword work{};    // the queue that writes, in order
    bool opened{}, finished{};
    Dword error{};   // of the first write that failed
    std::vector<const Interface*> interfaces() const override;

    bool mp4() const { return kind >= FileKind::mp4; }
    Dword characteristics() const override { return mp4() ? rateless : fixed_streams | rateless; }
    void shutting(Context& x) override {
        if (work) free_queue(x, std::exchange(work, 0));
        bytes.reset();
    }

    avi::WriteAt writer(Context& x) {
        return [&x, stream = bytes.get()](std::uint64_t at, std::span<const Byte> data) {
            const Scratch copy(x, data.size() + 8);
            x.memory.write(copy, data.data(), data.size());
            const auto count = copy + data.size();
            if (failed(Dword(x.invoke(stream, 7, at)))) return false; // SetCurrentPosition
            return !failed(Dword(x.invoke(stream, 12, copy, data.size(), count))) && x.memory.read<Dword>(count) == data.size();
        };
    }
    void open(Context& x) {
        if (std::exchange(opened, true)) return;
        std::vector<Items> types;
        muxer = make_muxer(kind);
        for (const auto& s : streams) types.push_back(read_items(x, s->type.get()));
        muxer->open(std::move(types));
    }
    void write(Context& x, std::size_t track, Packet packet) {
        if (down() || finished || error) return;
        const auto held = Ptr::add(x, bytes.get());
        open(x);
        if (!muxer->add(writer(x), track, std::move(packet))) error = e_fail;
    }

    Dword add_stream(Context& x, Dword id, Va type, std::shared_ptr<StreamSink>& out) override;
    Dword remove_stream(Context& x, Dword id) override {
        if (!mp4()) return e_sinks_fixed;
        const auto it = std::ranges::find(streams, id, [](const auto& s) { return s->id; });
        if (it == streams.end()) return e_stream_number;
        if (opened) return e_invalid_request;
        const auto s = *it;
        streams.erase(it);
        s->removed = true;
        s->shut_down(x, false);
        x.core.release(x, *s);
        return s_ok;
    }

    Va GetService(Context& x) {
        x.put(3, Va{});
        return down() ? e_shutdown : e_service;
    }
    Va BeginFinalize(Context& x) {
        if (down()) return e_shutdown;
        if (!x.arg(1)) return e_pointer;
        if (std::exchange(finishing_, true)) return e_invalid_request;
        const auto result = make_result(x, 0, x.arg(1), x.arg(2));
        const auto self = std::static_pointer_cast<FileSink>(shared_from_this());
        run_later(x, work, [self, result](Context& x) {
            if (!self->down()) {
                const auto held = Ptr::add(x, self->bytes.get());
                self->open(x);
                self->finished = true;
                if (!self->error && !self->muxer->finish(self->writer(x))) self->error = e_fail;
                if (!self->error) x.invoke(held.get(), 16); // Flush
            }
            complete(x, result, self->error);
            x.core.release(x, *result);
        });
        return s_ok;
    }
    Va EndFinalize(Context& x) {
        const auto result = x.core.as<AsyncResult>(x.arg(1));
        return result ? result->status(x) : e_invalid_arg;
    }
private:
    bool finishing_{};
};
constexpr Method finalizable_methods[] = {MEDIA_METHOD(FileSink, BeginFinalize), MEDIA_METHOD(FileSink, EndFinalize)};
constexpr Interface finalizable_type{"IMFFinalizableMediaSink", iid_finalizable_sink, &media_sink_type, finalizable_methods};
constexpr Method file_service_methods[] = {MEDIA_METHOD(FileSink, GetService)};
constexpr Interface file_service_type{"IMFGetService.FileSink", iid_get_service, nullptr, file_service_methods};
std::vector<const Interface*> FileSink::interfaces() const { return {&finalizable_type, &clock_sink_type, &event_generator_type, &file_service_type}; }

struct FileStream : StreamSink {
    int round{}; // samples from before a flush are not written
    unsigned requests_at_start() override { return 4; }

    std::shared_ptr<FileSink> file() const { return std::static_pointer_cast<FileSink>(sink.lock()); }
    std::shared_ptr<FileStream> self() { return std::static_pointer_cast<FileStream>(shared_from_this()); }

    Dword accepts(Context& x, Va media_type) override {
        const auto f = file();
        return f && can_hold(f->kind, read_items(x, media_type)) ? StreamSink::accepts(x, media_type) : e_media_type;
    }
    Va ProcessSample(Context& x) override {
        const auto f = file();
        if (removed || !f || f->down()) return e_sink_removed;
        if (!x.arg(1)) return e_invalid_arg;
        if (f->finished || (f->state != ClockState::running && f->state != ClockState::paused)) return e_not_accepting;
        if (f->error) return f->error;
        Packet packet;
        if (const auto hr = read_sample(x, x.arg(1), packet.data); failed(hr)) return hr;
        const Scratch cell(x, 8);
        if (failed(Dword(x.invoke(x.arg(1), 35, cell)))) return e_no_timestamp;
        packet.time = x.memory.read<Time>(cell);
        if (!failed(Dword(x.invoke(x.arg(1), 37, cell)))) packet.duration = x.memory.read<Time>(cell);
        const auto about = read_items(x, x.arg(1));
        packet.key = about.u32(sample_clean_point, 0);
        if (const auto t = about.u64(sample_decode_time)) packet.decode_time = Time(*t);
        run_later(x, f->work, [s = self(), r = round, p = std::make_shared<Packet>(std::move(packet))](Context& x) {
            const auto f = s->file();
            if (!f || s->removed) return;
            if (s->round == r) {
                const auto it = std::ranges::find(f->streams, static_cast<StreamSink*>(s.get()), &std::shared_ptr<StreamSink>::get);
                if (it != f->streams.end()) f->write(x, std::size_t(it - f->streams.begin()), std::move(*p));
            }
            if (f->state == ClockState::running) s->queue(x, me_sink_request);
        });
        return s_ok;
    }
    Va PlaceMarker(Context& x) override {
        const auto f = file();
        if (removed || !f || f->down()) return e_sink_removed;
        const auto context = std::make_shared<Value>(x.arg(3) ? read_variant(x, x.arg(3)) : Value{});
        run_later(x, f->work, [s = self(), context, r = round](Context& x) {
            const auto f = s->file();
            s->queue(x, me_sink_marker, s->round != r ? Dword(e_abort) : f ? f->error : Dword(s_ok), std::move(*context));
        });
        return s_ok;
    }
    Va Flush(Context&) override { return ++round, removed ? e_sink_removed : s_ok; }
};

Dword FileSink::add_stream(Context& x, Dword id, Va type, std::shared_ptr<StreamSink>& out) {
    if (!mp4()) return e_sinks_fixed;
    if (stream(id)) return e_sink_exists;
    if (opened) return e_invalid_request;
    if (!type) return e_invalid_arg;
    if (!can_hold(kind, read_items(x, type))) return e_media_type;
    out = x.core.make<FileStream>();
    out->outlives_sink = true;
    append(out, id, Ptr::add(x, type));
    return s_ok;
}

template<FileKind K> Va create_two(Context& x) { // the stream, a type for video and one for sound
    if (!x.arg(0) || !x.arg(3)) return e_pointer;
    std::vector<SinkStream> streams;
    if (x.arg(1)) streams.push_back({1, x.arg(1)});
    if (x.arg(2)) streams.push_back({2, x.arg(2)});
    Ptr sink;
    if (const auto hr = make_file_sink(x, K, x.arg(0), streams, sink); failed(hr)) return hr;
    x.put(3, sink.detach());
    return s_ok;
}
template<FileKind K, unsigned Out> Va create_one(Context& x) { // the stream, and its type unless the format has only one
    if (!x.arg(0) || !x.arg(Out)) return e_pointer;
    Ptr type;
    if constexpr (Out == 2) {
        if (!x.arg(1)) return e_pointer;
        type = Ptr::add(x, x.arg(1));
    } else {
        Items t;
        t.set(mt_major_type, Value::id(major_audio));
        t.set(mt_subtype, Value::id(audio_mp3));
        t.set(mt_rate, 44100);
        t.set(mt_channels, 2);
        type = Ptr::take(make_media_type(x, std::move(t))->pointer(media_type_type));
    }
    const std::array streams{SinkStream{1, type.get()}};
    Ptr sink;
    if (const auto hr = make_file_sink(x, K, x.arg(0), streams, sink); failed(hr)) return hr;
    x.put(Out, sink.detach());
    return s_ok;
}

constexpr Export exports[] = {
    {"mf.dll", "MFCreateMPEG4MediaSink", create_two<FileKind::mp4>}, {"mf.dll", "MFCreate3GPMediaSink", create_two<FileKind::mp4_mobile>},
    {"mf.dll", "MFCreateFMPEG4MediaSink", create_two<FileKind::mp4_fragments>}, {"mf.dll", "MFCreateADTSMediaSink", create_one<FileKind::adts, 2>},
    {"mf.dll", "MFCreateMP3MediaSink", create_one<FileKind::mp3, 1>},
    {"mfsrcsnk.dll", "MFCreateWAVEMediaSink", create_one<FileKind::wave, 2>}, {"mfsrcsnk.dll", "MFCreateAVIMediaSink", create_two<FileKind::avi>},
};

} // namespace

Dword make_file_sink(Context& x, FileKind kind, Va byte_stream, std::span<const SinkStream> streams, Ptr& out) {
    for (const auto& s : streams)
        if (!can_hold(kind, read_items(x, s.type))) return e_media_type;
    const auto sink = x.core.make<FileSink>();
    out = Ptr::take(sink->pointer(finalizable_type));
    sink->kind = kind;
    sink->bytes = Ptr::add(x, byte_stream);
    for (const auto& s : streams) {
        const auto stream = x.core.make<FileStream>();
        stream->outlives_sink = sink->mp4();
        sink->append(stream, s.id, Ptr::add(x, s.type));
    }
    return allocate_queue(x, sink->work);
}

} // namespace transmute::win64::media::mf

namespace transmute::win64::media {
std::span<const Export> mf_sink_exports() { return mf::exports; }
} // namespace transmute::win64::media
