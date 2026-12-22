#include "win64/media/mf_chain.hpp"
#include "win64/media/mf_sink.hpp"

#include <algorithm>

// The sink writer: encodes and converts samples for the streams of a media sink.
namespace transmute::win64::media::mf {
namespace {

constexpr Guid writer_callback = guid(0x48cb183e, 0x7b0b, 0x46f4, {0x82, 0x2e, 0x5e, 0x1d, 0x2d, 0xda, 0x43, 0x54});
constexpr Guid writer_no_converters = guid(0x98d5b065, 0x1374, 0x4847, {0x8d, 0x5d, 0x31, 0x52, 0x0f, 0xee, 0x71, 0x56});
constexpr Guid container_type = guid(0x150ff23f, 0x4abc, 0x478b, {0xac, 0x4f, 0xe1, 0x91, 0x6f, 0xba, 0x1c, 0xca});
constexpr Guid iid_codec_api = guid(0x901db4c7, 0x31ce, 0x41a2, {0x85, 0xdc, 0x8f, 0xa0, 0xbf, 0x41, 0xb8, 0xda});

struct KindName { Guid id; std::u16string_view extension; FileKind kind; };
constexpr KindName kinds[] = {
    {guid(0xdc6cd05d, 0xb9d0, 0x40ef, {0xbd, 0x35, 0xfa, 0x62, 0x2c, 0x1a, 0xb2, 0x8a}), u".mp4", FileKind::mp4},
    {guid(0x34c50167, 0x4472, 0x4f34, {0x9e, 0xa0, 0xc4, 0x9f, 0xba, 0xcf, 0x03, 0x7d}), u".3gp", FileKind::mp4_mobile},
    {guid(0x9ba876f1, 0x419f, 0x4b77, {0xa1, 0xe0, 0x35, 0x95, 0x9d, 0x9d, 0x40, 0x04}), u"", FileKind::mp4_fragments},
    {guid(0xe438b912, 0x83f1, 0x4de6, {0x9e, 0x3a, 0x9f, 0xfb, 0xc6, 0xdd, 0x24, 0xd1}), u".mp3", FileKind::mp3},
    {guid(0x132fd27d, 0x0f02, 0x43de, {0xa3, 0x01, 0x38, 0xfb, 0xbb, 0xb3, 0x83, 0x4e}), u".aac", FileKind::adts},
    {guid(0x64c3453c, 0x0f26, 0x4741, {0xbe, 0x63, 0x87, 0xbd, 0xf8, 0xbb, 0x93, 0x5b}), u".wav", FileKind::wave},
    {guid(0x7edfe8af, 0x402f, 0x4d76, {0xa3, 0x3c, 0x61, 0x9f, 0xd1, 0x57, 0xd0, 0xf1}), u".avi", FileKind::avi},
    {{}, u".m4a", FileKind::mp4}, {{}, u".m4v", FileKind::mp4}, {{}, u".mov", FileKind::mp4}, {{}, u".adts", FileKind::adts},
};
std::optional<FileKind> kind_of(const Guid& id) {
    for (const auto& k : kinds) if (k.id != null_guid && k.id == id) return k.kind;
    return {};
}
std::optional<FileKind> kind_of(std::u16string url) {
    for (auto& c : url) if (c >= u'A' && c <= u'Z') c += 32;
    for (const auto& k : kinds) if (!k.extension.empty() && url.ends_with(k.extension)) return k.kind;
    return {};
}

struct WriterStream {
    Dword number{};
    Items target, input;     // of the sink, and of the program
    Chain chain;
    Gate gate;
    Ptr sink;                // IMFStreamSink
    struct Entry { Ptr sample; Value context; Dword marker{}; };
    std::deque<Entry> pending;
    unsigned requests{};
    bool ended{};            // all is with the sink, or was never to be
    Dword error{};
    // MF_SINK_WRITER_STATISTICS, without its size.
    Time last_received{}, last_encoded{}, last_processed{}, last_tick{}, last_request{};
    Va received{}, encoded{}, processed{}, ticks{}, queued_bytes{}, processed_bytes{};
};
constexpr Dword marker_default = 0, marker_end = 1; // MFSTREAMSINK_MARKER_TYPE

struct Writer : Object {
    Ptr callback, attributes, bytes, sink, clock;
    Device device;
    std::optional<FileKind> kind; // of the file, or none for a sink of the program
    bool owns_bytes{}, no_converters{};
    std::vector<std::shared_ptr<WriterStream>> streams;
    enum class Phase { setup, writing, finished } phase{};
    Va moved{};        // an event: a stream has gone on
    Dword answers{};   // the queue that calls the program back
    std::vector<const Interface*> interfaces() const override;
    std::weak_ptr<Writer> self() { return std::static_pointer_cast<Writer>(shared_from_this()); }

    Dword setup(Context& x, Va given) {
        moved = x.make_event(true);
        if (given) {
            attributes = Ptr::add(x, given);
            const auto options = read_items(x, given);
            if (const auto* v = options.find(writer_callback); v && v->unknown) callback = x.query(v->unknown.get(), iid_sink_writer_callback);
            no_converters = options.u32(writer_no_converters, 0);
        }
        return callback ? allocate_queue(x, answers) : Dword(s_ok);
    }
    WriterStream& add_stream(Context& x, Items type) {
        auto s = std::make_shared<WriterStream>();
        s->number = Dword(streams.size());
        s->input = type.copy(x);
        s->target = std::move(type);
        s->gate.make(x);
        streams.push_back(std::move(s));
        return *streams.back();
    }
    // The streams that a sink of the program has.
    Dword adopt(Context& x, Va media_sink) {
        sink = Ptr::add(x, media_sink);
        const Scratch cell(x, 8);
        if (const auto hr = Dword(x.invoke(media_sink, 6, cell)); failed(hr)) return hr;
        const auto count = x.memory.read<Dword>(cell);
        for (Dword i = 0; i < count; ++i) {
            if (const auto hr = Dword(x.invoke(media_sink, 7, i, cell)); failed(hr)) return hr;
            auto stream = Ptr::take(x.memory.read<Va>(cell));
            Items type;
            if (!failed(Dword(x.invoke(stream.get(), 9, cell)))) {
                const auto handler = Ptr::take(x.memory.read<Va>(cell));
                if (!failed(Dword(x.invoke(handler.get(), 7, cell)))) type = read_items(x, Ptr::take(x.memory.read<Va>(cell)).get());
            }
            add_stream(x, std::move(type)).sink = std::move(stream);
        }
        return s_ok;
    }

    void closing(Context& x) override {
        phase = Phase::finished;
        const auto signal = std::exchange(moved, 0);
        finish_sink(x);
        for (auto& s : streams) s->gate.close(x);
        streams.clear();
        if (answers) free_queue(x, std::exchange(answers, 0));
        x.close(signal);
        for (auto* p : {&callback, &attributes, &device.manager}) p->reset();
    }
    void finish_sink(Context& x) {
        if (clock) x.invoke(clock.get(), 14); // Stop
        if (sink) {
            x.invoke(sink.get(), 9, 0);       // SetPresentationClock
            if (kind) x.invoke(sink.get(), 11);
        }
        if (bytes && owns_bytes) x.invoke(bytes.get(), 17);
        for (auto* p : {&clock, &sink, &bytes}) p->reset();
    }
    WriterStream* find(Dword n) const { return n < streams.size() ? streams[n].get() : nullptr; }

    // ---- Setup ---------------------------------------------------------

    Va AddStream(Context& x) {
        if (!x.arg(1)) return e_invalid_arg;
        if (!x.arg(2)) return e_pointer;
        if (phase != Phase::setup) return e_invalid_request;
        auto type = read_items(x, x.arg(1));
        if (kind) {
            if (!can_hold(*kind, type)) return e_media_type;
        } else {
            const Scratch cell(x, 8);
            if (const auto hr = Dword(x.invoke(sink.get(), 3, cell)); failed(hr)) return hr;
            if (x.memory.read<Dword>(cell) & 1) return e_sinks_fixed;
        }
        x.put(2, add_stream(x, std::move(type)).number);
        return s_ok;
    }
    Va SetInputMediaType(Context& x) {
        if (!x.arg(2)) return e_invalid_arg;
        auto* s = find(x.u32(1));
        if (!s) return e_stream_number;
        if (phase == Phase::finished) return e_invalid_request;
        const auto type = read_items(x, x.arg(2));
        const auto options = x.arg(3) ? read_items(x, x.arg(3)) : Items{};
        return s->gate.alone(x, [&]() -> Dword {
            Chain chain;
            if (const auto hr = choose(x, type, s->target, options, chain); failed(hr)) return hr;
            if (phase == Phase::writing) empty(x, *s);
            s->input = type.copy(x);
            s->chain = std::move(chain);
            if (phase == Phase::writing) begin(x, *s);
            return s_ok;
        });
    }
    Dword choose(Context& x, const Items& input, const Items& target, const Items& options, Chain& chain) {
        if (!input.id(mt_major_type) || !input.id(mt_subtype)) return e_media_type;
        if (target.list.empty() || satisfies(input, target)) return s_ok;
        if (input.id(mt_major_type) != target.id(mt_major_type) || is_coded(input)) return e_media_type;
        if (!is_coded(target)) {
            auto s = no_converters ? std::nullopt : make_converter(x, input, target, false);
            if (!s) return e_media_type;
            chain.stages.push_back(std::move(*s));
            return s_ok;
        }
        const bool sound = target.id(mt_major_type) == major_audio;
        const auto category = sound ? category_audio_encoder : category_video_encoder;
        const TypeInfo output{*target.id(mt_major_type), *target.id(mt_subtype)};
        const auto found = find_transforms(x, category, 0, nullptr, &output);
        Dword hr = e_no_codec;
        for (const auto& activate : found) {
            Stage s;
            s.category = category;
            if (!failed(hr) || !(s.transform = activate_transform(x, *activate))) continue;
            configure(x, s.transform.get(), options);
            if (hr = set_output(x, s, target); failed(hr)) continue;
            hr = e_media_type;
            const auto types = offered_inputs(x, s.transform.get());
            const auto direct = std::ranges::find_if(types, [&](const Items& t) { return satisfies(t, input); });
            if (direct != types.end()) {
                // The type of the program says more than the offer.
                if (!failed(hr = set_input(x, s, input)) || !failed(hr = set_input(x, s, *direct))) {
                    chain.stages.push_back(std::move(s));
                    continue;
                }
            }
            if (no_converters) continue;
            for (const auto& t : types) {
                auto c = make_converter(x, input, t, false);
                if (!c || failed(set_input(x, s, c->out))) continue;
                chain.stages.push_back(std::move(*c));
                chain.stages.push_back(std::move(s));
                hr = s_ok;
                break;
            }
        }
        for (const auto& activate : found) x.core.release(x, *activate);
        return hr;
    }
    // Settings for the encoder, named as ICodecAPI has them.
    static void configure(Context& x, Va transform, const Items& options) {
        const auto api = options.list.empty() ? Ptr{} : x.query(transform, iid_codec_api);
        if (!api) return;
        const Scratch cells(x, 40);
        for (const auto& [key, value] : options.list) {
            x.memory.write(cells, key);
            write_variant(x, cells + 16, value);
            x.invoke(api.get(), 9, cells, cells + 16);
            x.system("ole32.dll", "PropVariantClear", cells + 16);
        }
    }
    static void begin(Context& x, WriterStream& s) {
        s.chain.message(x, message_begin);
        s.chain.message(x, message_start_of_stream);
    }

    Va BeginWriting(Context& x) {
        if (phase != Phase::setup || streams.empty()) return e_invalid_request;
        std::vector<Ptr> types;
        for (const auto& s : streams) {
            const auto* made = s->chain.type();
            auto type = (made ? *made : s->input).copy(x);
            // The encoder need not repeat all that was asked for.
            for (const auto& [key, value] : s->target.list) if (!type.find(key)) type.set(key, value.copy(x));
            types.push_back(make_type(x, type));
        }
        if (kind) {
            std::vector<SinkStream> list;
            for (std::size_t i = 0; i < types.size(); ++i) list.push_back({Dword(i + 1), types[i].get()});
            Ptr made;
            if (const auto hr = make_file_sink(x, *kind, bytes.get(), list, made); failed(hr)) return hr;
            sink = x.query(made.get(), iid_media_sink);
        }
        const Scratch cell(x, 8);
        for (std::size_t i = 0; i < streams.size(); ++i) {
            auto& s = *streams[i];
            if (s.sink) continue;
            const auto hr = Dword(kind ? x.invoke(sink.get(), 7, i, cell) : x.invoke(sink.get(), 4, i + 1, types[i].get(), cell));
            if (failed(hr)) return hr;
            s.sink = Ptr::take(x.memory.read<Va>(cell));
        }
        for (auto& s : streams) {
            begin(x, *s);
            listen(x, s);
        }
        // The sink has no clock to keep up with, but follows its state.
        if (const auto hr = Dword(x.system("mf.dll", "MFCreatePresentationClock", cell)); failed(hr)) return hr;
        clock = Ptr::take(x.memory.read<Va>(cell));
        if (const auto hr = Dword(x.system("mfplat.dll", "MFCreateSystemTimeSource", cell)); failed(hr)) return hr;
        const auto source = Ptr::take(x.memory.read<Va>(cell));
        x.invoke(clock.get(), 8, source.get());
        if (const auto hr = Dword(x.invoke(sink.get(), 9, clock.get())); failed(hr)) return hr;
        phase = Phase::writing;
        return Dword(x.invoke(clock.get(), 13, 0)); // Start
    }

    // ---- The sink ------------------------------------------------------

    // The callback may still be under way when the file is complete, which
    // lets go of the sinks, and when the writer goes.
    void listen(Context& x, const std::shared_ptr<WriterStream>& s) {
        const auto back = make_callback(x, [weak = self(), stream = std::weak_ptr(s)](Context& x, Va result) {
            const auto w = weak.lock();
            const auto s = stream.lock();
            if (!w || !s || !w->moved) return;
            const auto from = Ptr::add(x, s->sink.get());
            if (!from) return;
            const Scratch cell(x, 8);
            x.memory.write<Va>(cell, 0);
            if (failed(Dword(x.invoke(from.get(), 5, result, cell)))) return;
            const auto event = Ptr::take(x.memory.read<Va>(cell));
            if (!w->moved) return;
            w->heard(x, event.get(), *s);
            if (w->moved) w->listen(x, s);
        });
        const auto generator = Ptr::add(x, s->sink.get());
        if (!generator) return;
        x.invoke(generator.get(), 4, back.get(), generator.get());
    }
    void heard(Context& x, Va event, WriterStream& s) {
        const Scratch cell(x, 32);
        x.invoke(event, 33, cell);
        x.invoke(event, 35, cell + 4);
        const auto [type, status] = x.memory.read<std::array<Dword, 2>>(cell);
        if (type == me_sink_request) {
            ++s.requests;
            s.last_request = system_time();
            s.gate.alone(x, [&] { return deliver(x, s), 0; });
        } else if (type == me_sink_marker) {
            x.memory.write(cell + 8, std::array<Va, 3>{});
            x.invoke(event, 36, cell + 8);
            const auto context = x.memory.read<Va>(cell + 16);
            x.system("ole32.dll", "PropVariantClear", cell + 8);
            if (context == end_mark) s.ended = true;
            else if (callback)
                run_later(x, answers, [weak = self(), n = s.number, context](Context& x) {
                    const auto w = weak.lock();
                    if (w && w->callback) x.invoke(Ptr::add(x, w->callback.get()).get(), 4, n, context); // OnMarker
                });
        }
        if (failed(status)) s.error = status;
        if (moved) x.set_event(moved);
    }
    static constexpr Va end_mark = 0x7e4d'454e'444d'0001; // the context of our own marker

    // Gives the sink what it asks for. The gate of the stream is held.
    void deliver(Context& x, WriterStream& s) {
        while (!s.pending.empty() && (s.pending.front().sample ? s.requests > 0 : true)) {
            const auto entry = std::move(s.pending.front());
            s.pending.pop_front();
            const auto to = Ptr::add(x, s.sink.get());
            if (!to) return;
            Dword hr;
            if (entry.sample) {
                --s.requests;
                const Scratch cell(x, 8);
                x.invoke(entry.sample.get(), 45, cell); // GetTotalLength
                const auto size = x.memory.read<Dword>(cell);
                if (!failed(Dword(x.invoke(entry.sample.get(), 35, cell)))) s.last_processed = x.memory.read<Time>(cell);
                hr = Dword(x.invoke(to.get(), 10, entry.sample.get()));
                s.queued_bytes -= std::min<Va>(s.queued_bytes, size);
                s.processed_bytes += size;
                ++s.processed;
            } else {
                const Scratch cells(x, 24);
                write_variant(x, cells, entry.context);
                hr = Dword(x.invoke(to.get(), 11, entry.marker, 0, cells)); // PlaceMarker
                if (failed(hr) && entry.marker == marker_end) s.ended = true;
            }
            if (failed(hr)) s.error = hr;
        }
        if (moved) x.set_event(moved);
    }
    void enqueue(Context& x, WriterStream& s, std::deque<Ptr>& samples) {
        const Scratch cell(x, 8);
        for (auto& sample : samples) {
            x.memory.write<Dword>(cell, 0);
            x.invoke(sample.get(), 45, cell);
            s.queued_bytes += x.memory.read<Dword>(cell);
            if (!failed(Dword(x.invoke(sample.get(), 35, cell)))) s.last_encoded = x.memory.read<Time>(cell);
            ++s.encoded;
            s.pending.push_back({std::move(sample), {}, 0});
        }
        samples.clear();
        deliver(x, s);
    }
    // Takes out what the encoder still has.
    void empty(Context& x, WriterStream& s) {
        std::deque<Ptr> out;
        if (const auto hr = s.chain.drain(x, out); failed(hr)) s.error = hr;
        enqueue(x, s, out);
    }

    // ---- Writing -------------------------------------------------------

    Va WriteSample(Context& x) {
        if (!x.arg(2)) return e_invalid_arg;
        auto* s = find(x.u32(1));
        if (!s) return e_stream_number;
        if (phase != Phase::writing) return e_invalid_request;
        return s->gate.alone(x, [&]() -> Dword {
            if (s->error) return s->error;
            const Scratch cell(x, 8);
            if (!failed(Dword(x.invoke(x.arg(2), 35, cell)))) s->last_received = x.memory.read<Time>(cell);
            ++s->received;
            std::deque<Ptr> out;
            const auto hr = s->chain.push(x, x.arg(2), out);
            enqueue(x, *s, out);
            return hr;
        });
    }
    Va SendStreamTick(Context& x) {
        auto* s = find(x.u32(1));
        if (!s) return e_stream_number;
        if (phase != Phase::writing) return e_invalid_request;
        s->last_tick = Time(x.arg(2));
        ++s->ticks;
        return s_ok;
    }
    Va PlaceMarker(Context& x) {
        if (!callback) return e_invalid_request;
        auto* s = find(x.u32(1));
        if (!s) return e_stream_number;
        if (phase != Phase::writing) return e_invalid_request;
        return s->gate.alone(x, [&] {
            s->pending.push_back({{}, Value::u64(x.arg(2)), marker_default});
            deliver(x, *s);
            return s_ok;
        });
    }
    Va NotifyEndOfSegment(Context& x) {
        return each(x, [&](WriterStream& s) { empty(x, s); });
    }
    Va Flush(Context& x) {
        return each(x, [&](WriterStream& s) {
            s.chain.flush(x);
            s.pending.clear();
            s.queued_bytes = 0;
            x.invoke(s.sink.get(), 12);
        });
    }
    template<class F> Va each(Context& x, F&& body) {
        const auto n = x.u32(1);
        if (n != 0xfffffffe && !find(n)) return e_stream_number; // MF_SINK_WRITER_ALL_STREAMS
        if (phase != Phase::writing) return e_invalid_request;
        for (auto& s : streams)
            if (n == 0xfffffffe || n == s->number) s->gate.alone(x, [&] { return body(*s), 0; });
        return s_ok;
    }

    Va Finalize(Context& x) {
        if (phase != Phase::writing) return e_invalid_request;
        phase = Phase::finished;
        if (!callback) return complete_file(x);
        const auto own = std::static_pointer_cast<Writer>(shared_from_this());
        add_ref();
        x.close(x.spawn([own](Context& x) {
            const auto hr = own->complete_file(x);
            const auto to = Ptr::add(x, own->callback.get());
            x.invoke(to.get(), 3, hr); // OnFinalize
            x.core.release(x, *own);
        }));
        return s_ok;
    }
    Dword complete_file(Context& x) {
        for (auto& s : streams)
            s->gate.alone(x, [&] {
                empty(x, *s);
                s->pending.push_back({{}, Value::u64(end_mark), marker_end});
                deliver(x, *s);
                return 0;
            });
        while (!std::ranges::all_of(streams, [](const auto& s) { return s->ended || s->error; })) {
            x.wait(moved, ~0u);
            x.reset_event(moved);
        }
        Dword hr = s_ok;
        for (const auto& s : streams) if (s->error) hr = s->error;
        if (const auto last = x.query(sink.get(), iid_finalizable_sink)) {
            const auto done = x.make_event(true);
            const auto status = std::make_shared<Dword>();
            const auto held = std::make_shared<Ptr>(Ptr::add(x, last.get()));
            const auto back = make_callback(x, [=](Context& x, Va result) {
                *status = Dword(x.invoke(held->get(), 13, result)); // EndFinalize
                held->reset();
                x.set_event(done);
            }, multithreaded_queue);
            const auto begun = Dword(x.invoke(last.get(), 12, back.get(), 0));
            if (!failed(begun)) x.wait(done, ~0u);
            x.close(done);
            if (!failed(hr)) hr = failed(begun) ? begun : *status;
        }
        finish_sink(x);
        for (auto& s : streams) s->sink.reset();
        return hr;
    }

    // ---- Services ------------------------------------------------------

    Va GetServiceForStream(Context& x) {
        if (!x.arg(3) || !x.arg(4)) return e_pointer;
        x.put(4, Va{});
        const auto service = x.arg(2) ? x.id(2) : null_guid;
        const auto from = [&](Va object) -> Va {
            if (service == null_guid) return Dword(x.invoke(object, 0, x.arg(3), x.arg(4)));
            const auto provider = x.query(object, iid_get_service);
            return provider ? Va{Dword(x.invoke(provider.get(), 3, x.arg(2), x.arg(3), x.arg(4)))} : Va{e_service};
        };
        if (x.u32(1) == ~0u) return sink && phase != Phase::setup ? from(sink.get()) : Va{e_service}; // MF_SINK_WRITER_MEDIASINK
        const auto* s = find(x.u32(1));
        if (!s) return e_stream_number;
        if (!s->chain.stages.empty()) return from(s->chain.stages.back().transform.get());
        return s->sink && phase != Phase::setup ? from(s->sink.get()) : Va{e_service};
    }
    Va GetStatistics(Context& x) {
        if (!x.arg(2)) return e_pointer;
        constexpr Dword size = 112;
        if (x.memory.read<Dword>(x.arg(2)) != size) return e_invalid_arg;
        const auto* s = find(x.u32(1));
        if (!s) return e_stream_number;
        const Va out = x.arg(2);
        x.memory.write(out + 8, std::array<Va, 9>{Va(s->last_received), Va(s->last_encoded), Va(s->last_processed), Va(s->last_tick), Va(s->last_request),
                                                 s->received, s->encoded, s->processed, s->ticks});
        x.memory.write<Dword>(out + 80, Dword(s->queued_bytes));
        x.memory.write(out + 88, s->processed_bytes);
        x.memory.write(out + 96, std::array<Dword, 4>{s->requests, 0, 0, 0});
        return s_ok;
    }
    Va GetTransformForStream(Context& x) {
        if (!x.arg(4)) return e_pointer;
        x.put(4, Va{});
        const auto* s = find(x.u32(1));
        if (!s) return e_stream_number;
        if (x.u32(2) >= s->chain.stages.size()) return e_index;
        const auto& stage = s->chain.stages[x.u32(2)];
        x.put(3, stage.category);
        x.add_ref(stage.transform.get());
        x.put(4, stage.transform.get());
        return s_ok;
    }
};
constexpr Method writer_methods[] = {
    MEDIA_METHOD(Writer, AddStream), MEDIA_METHOD(Writer, SetInputMediaType), MEDIA_METHOD(Writer, BeginWriting), MEDIA_METHOD(Writer, WriteSample),
    MEDIA_METHOD(Writer, SendStreamTick), MEDIA_METHOD(Writer, PlaceMarker), MEDIA_METHOD(Writer, NotifyEndOfSegment), MEDIA_METHOD(Writer, Flush),
    MEDIA_METHOD(Writer, Finalize), MEDIA_METHOD(Writer, GetServiceForStream), MEDIA_METHOD(Writer, GetStatistics),
};
constexpr Interface writer_type{"IMFSinkWriter", iid_sink_writer, nullptr, writer_methods};
constexpr Method writer_ex_methods[] = {MEDIA_METHOD(Writer, GetTransformForStream)};
constexpr Interface writer_ex_type{"IMFSinkWriterEx", iid_sink_writer_ex, &writer_type, writer_ex_methods};
std::vector<const Interface*> Writer::interfaces() const { return {&writer_ex_type}; }

Va give_writer(Context& x, const std::shared_ptr<Writer>& writer, Dword hr, Va out) {
    if (!failed(hr)) return x.give(out, writer, writer_type);
    x.core.release(x, *writer);
    return hr;
}
Va from_url(Context& x) {
    if (!x.arg(3)) return e_invalid_arg;
    x.put(3, Va{});
    if (!x.arg(0) && !x.arg(1)) return e_invalid_arg;
    std::optional<FileKind> kind;
    if (const auto id = x.arg(2) ? read_items(x, x.arg(2)).id(container_type) : std::nullopt) {
        if (!(kind = kind_of(*id))) return e_byte_stream_type;
    } else if (!x.arg(0)) return e_invalid_arg;
    else if (!(kind = kind_of(x.text(x.arg(0), true)))) return e_byte_stream_type;
    Ptr bytes = Ptr::add(x, x.arg(1));
    if (!bytes) {
        const auto url = x.text(x.arg(0), true);
        constexpr Dword write = 2, replace = 4; // MF_ACCESSMODE_WRITE, MF_OPENMODE_DELETE_IF_EXIST
        if (const auto hr = open_file_stream(x, write, replace, 0, url_path(x, url).value_or(url), bytes); failed(hr)) return hr;
    }
    const auto writer = x.core.make<Writer>();
    writer->kind = kind;
    writer->owns_bytes = !x.arg(1);
    writer->bytes = std::move(bytes);
    return give_writer(x, writer, writer->setup(x, x.arg(2)), x.arg(3));
}
Va from_sink(Context& x) {
    if (!x.arg(2)) return e_invalid_arg;
    x.put(2, Va{});
    if (!x.arg(0)) return e_invalid_arg;
    const auto writer = x.core.make<Writer>();
    auto hr = writer->setup(x, x.arg(1));
    if (!failed(hr)) hr = writer->adopt(x, x.arg(0));
    return give_writer(x, writer, hr, x.arg(2));
}

constexpr Export exports[] = {
    {"mfreadwrite.dll", "MFCreateSinkWriterFromURL", from_url}, {"mfreadwrite.dll", "MFCreateSinkWriterFromMediaSink", from_sink},
};

} // namespace
} // namespace transmute::win64::media::mf

namespace transmute::win64::media {
std::span<const Export> mf_writer_exports() { return mf::exports; }
} // namespace transmute::win64::media
