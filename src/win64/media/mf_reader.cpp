#include "win64/media/mf_chain.hpp"

#include <algorithm>

// The source reader: samples of a media source on demand, decoded and
// converted when the program asks for a type the source does not have.
namespace transmute::win64::media::mf {
namespace {

constexpr Guid reader_callback = guid(0x1e3dbeac, 0xbb43, 0x4c35, {0xb5, 0x07, 0xcd, 0x64, 0x44, 0x64, 0xc9, 0x65});
constexpr Guid reader_device = guid(0xec822da2, 0xe1e9, 0x4b29, {0xa0, 0xd8, 0x56, 0x3c, 0x71, 0x9f, 0x52, 0x69});
constexpr Guid reader_processing = guid(0xfb394f3d, 0xccf1, 0x42ee, {0xbb, 0xb3, 0xf9, 0xb8, 0x45, 0xd5, 0x68, 0x1d});
constexpr Guid reader_advanced = guid(0x0f81da2c, 0xb537, 0x4672, {0xa8, 0xb2, 0xa6, 0x81, 0xb1, 0x73, 0x07, 0xa3});
constexpr Guid reader_bind_flags = guid(0x33f3197b, 0xf73a, 0x4e14, {0x8d, 0x85, 0x0e, 0x4c, 0x43, 0x68, 0x78, 0x8d});
constexpr Guid reader_disconnect = guid(0x56b67165, 0x219e, 0x456d, {0xa2, 0x2e, 0x2d, 0x30, 0x04, 0xc7, 0xfe, 0x56});
constexpr Guid reader_characteristics = guid(0x6d23f5c8, 0xc5d7, 0x4a9b, {0x99, 0x71, 0x5d, 0x11, 0xf8, 0xbc, 0xa8, 0x80});
constexpr Guid readwrite_no_converters = guid(0x98d5b065, 0x1374, 0x4847, {0x8d, 0x5d, 0x31, 0x52, 0x0f, 0xee, 0x71, 0x56});
constexpr Guid class_factory = guid(0x48e2ed0f, 0x98c2, 0x4a37, {0xbe, 0xd5, 0x16, 0x63, 0x12, 0xdd, 0xd8, 0x3f});
constexpr Guid class_reader = guid(0x1777133c, 0x0881, 0x411b, {0xa5, 0x77, 0xad, 0x54, 0x5f, 0x07, 0x14, 0xc4});
constexpr Guid iid_factory = guid(0xe7fe2e12, 0x661c, 0x40da, {0x92, 0xf9, 0x4f, 0x00, 0x2a, 0xb6, 0x76, 0x27});

// Stream numbers with a meaning of their own.
enum : Dword { first_video = 0xfffffffc, first_audio, any_stream, whole_source };
// What ReadSample reports (MF_SOURCE_READER_FLAG).
enum : Dword { flag_error = 1, flag_end = 2, flag_new_type = 0x20, flag_tick = 0x100 };

struct Reader;

// What a read ends with.
struct Answer {
    Dword status{}, stream{}, flags{};
    Time time{};
    Ptr sample;
};

struct ReaderStream {
    Dword number{};
    Ptr descriptor, handler;
    std::vector<Items> native;
    std::size_t chosen{};       // of the native types
    Ptr media;                  // IMFMediaStream, once the source has announced it
    bool selected{};
    Chain chain;
    Items current;              // the type of what is read
    std::deque<Answer> ready;
    bool ended{}, fresh{true};  // fresh: nothing since the source started
    unsigned reads{};           // that wait for a sample
    unsigned asked{}, stale{};  // requests to the source, and those whose samples no one wants
    bool waits_start{};         // samples from before a seek may still come
    Dword error{};
    Time last{};
    Va arrived{};               // an event
};

struct Reader : Object {
    Ptr attributes, source, presentation, callback;
    Device device;
    Items options;
    bool own_source{}, started{}, restart{}, flushing{}, closed{};
    std::vector<std::shared_ptr<ReaderStream>> streams;
    Gate gate;         // for the streams
    Dword answers{};   // the queue that calls the program back, in order
    std::weak_ptr<Reader> self() { return std::static_pointer_cast<Reader>(shared_from_this()); }
    std::vector<const Interface*> interfaces() const override;

    template<class F> auto alone(Context& x, F&& body) { return gate.alone(x, std::forward<F>(body)); }

    Dword setup(Context& x, Va media_source, Va given, bool owned) {
        source = Ptr::add(x, media_source);
        own_source = owned;
        if (given) {
            attributes = Ptr::add(x, given);
            options = read_items(x, given);
            if (const auto* v = options.find(reader_callback); v && v->unknown) callback = x.query(v->unknown.get(), iid_source_reader_callback);
            if (const auto* v = options.find(reader_device); v && v->unknown) {
                constexpr Guid manager9 = guid(0xa0cade0f, 0x06d5, 0x4cf4, {0xa1, 0xc7, 0xf3, 0xcd, 0xd7, 0x25, 0xaa, 0x75});
                device.d3d9 = bool(device.manager = x.query(v->unknown.get(), manager9));
                if (!device.d3d9) device.manager = x.query(v->unknown.get(), iid_dxgi_manager);
                device.bind_flags = options.u32(reader_bind_flags);
            }
        }
        const Scratch s(x, 24);
        if (const auto hr = Dword(x.invoke(source.get(), 8, s)); failed(hr)) return hr;
        presentation = Ptr::take(x.memory.read<Va>(s));
        if (const auto hr = Dword(x.invoke(presentation.get(), 33, s)); failed(hr)) return hr;
        const auto count = x.memory.read<Dword>(s);
        for (Dword i = 0; i < count; ++i) {
            auto t = std::make_shared<ReaderStream>();
            t->number = i;
            if (const auto hr = Dword(x.invoke(presentation.get(), 34, i, s, s + 8)); failed(hr)) return hr;
            t->selected = x.memory.read<Dword>(s);
            t->descriptor = Ptr::take(x.memory.read<Va>(s + 8));
            if (const auto hr = Dword(x.invoke(t->descriptor.get(), 34, s)); failed(hr)) return hr;
            t->handler = Ptr::take(x.memory.read<Va>(s));
            for (Dword k = 0;; ++k) {
                if (failed(Dword(x.invoke(t->handler.get(), 5, k, s)))) break;
                const auto type = Ptr::take(x.memory.read<Va>(s));
                t->native.push_back(read_items(x, type.get()));
            }
            if (t->native.empty()) return e_type_not_set;
            t->current = t->native.front().copy(x);
            t->arrived = x.make_event(true);
            streams.push_back(std::move(t));
        }
        gate.make(x);
        if (callback)
            if (const auto hr = allocate_queue(x, answers); failed(hr)) return hr;
        listen(x, source.get());
        return s_ok;
    }

    void closing(Context& x) override {
        closed = true;
        if (source && (own_source || !options.u32(reader_disconnect, 0))) x.invoke(source.get(), 12); // Shutdown
        for (auto& s : streams) x.close(std::exchange(s->arrived, 0));
        gate.close(x);
        if (answers) free_queue(x, std::exchange(answers, 0));
        streams.clear();
        for (auto* p : {&presentation, &source, &callback, &device.manager, &attributes}) p->reset();
        options = {};
    }

    // ---- Streams -------------------------------------------------------

    ReaderStream* find(Dword number) {
        if (number == first_video || number == first_audio) {
            const auto& major = number == first_video ? major_video : major_audio;
            for (auto& s : streams) if (s->native.front().id(mt_major_type) == major) return s.get();
            return nullptr;
        }
        return number < streams.size() ? streams[number].get() : nullptr;
    }

    Va GetStreamSelection(Context& x) {
        const auto* s = find(x.u32(1));
        if (!s) return e_stream_number;
        return x.put(2, Dword(s->selected)) ? s_ok : e_pointer;
    }
    Va SetStreamSelection(Context& x) {
        const auto on = x.u32(2) != 0;
        if (x.u32(1) == any_stream) {
            for (auto& s : streams) select(*s, on);
            return s_ok;
        }
        auto* s = find(x.u32(1));
        if (!s) return e_stream_number;
        select(*s, on);
        return s_ok;
    }
    void select(ReaderStream& s, bool on) {
        if (std::exchange(s.selected, on) == on) return;
        restart = true;
        if (!on) forget(s);
    }
    static void forget(ReaderStream& s) {
        s.ready.clear();
        s.stale = s.asked;
        s.error = 0;
    }

    Va GetNativeMediaType(Context& x) {
        const auto* s = find(x.u32(1));
        if (!s) return e_stream_number;
        const auto i = x.u32(2) == ~0u ? s->chosen : x.u32(2);
        if (i >= s->native.size()) return e_no_more_types;
        return x.arg(3) ? x.give(x.arg(3), make_media_type(x, s->native[i].copy(x)), media_type_type) : Va{e_pointer};
    }
    Va GetCurrentMediaType(Context& x) {
        const auto* s = find(x.u32(1));
        if (!s) return e_stream_number;
        return x.arg(2) ? x.give(x.arg(2), make_media_type(x, s->current.copy(x)), media_type_type) : Va{e_pointer};
    }

    // ---- The choice of transforms --------------------------------------

    Va SetCurrentMediaType(Context& x) {
        if (!x.arg(3) || x.arg(2)) return e_invalid_arg;
        auto* s = find(x.u32(1));
        if (!s) return e_stream_number;
        const auto wanted = read_items(x, x.arg(3));
        if (!wanted.id(mt_major_type) || !wanted.id(mt_subtype)) return e_invalid_arg;
        return alone(x, [&] { return s->reads ? e_invalid_request : choose(x, *s, wanted); });
    }
    void use(Context& x, ReaderStream& s, std::size_t native, Chain chain) {
        x.invoke(s.handler.get(), 6, make_type(x, s.native[native]).get()); // SetCurrentMediaType
        s.chosen = native;
        s.chain = std::move(chain);
        s.chain.device = &device;
        s.current = (s.chain.type() ? *s.chain.type() : s.native[native]).copy(x);
        s.chain.message(x, message_begin);
        s.chain.message(x, message_start_of_stream);
    }
    Dword choose(Context& x, ReaderStream& s, const Items& wanted) {
        // As the source has it.
        for (std::size_t i = 0; i < s.native.size(); ++i)
            if (satisfies(s.native[i], wanted)) return use(x, s, i, {}), s_ok;
        Dword hr = e_no_codec;
        for (std::size_t i = 0; i < s.native.size(); ++i) {
            Chain chain;
            const auto& native = s.native[i];
            if (native.id(mt_major_type) != wanted.id(mt_major_type)) continue;
            if (is_coded(native)) {
                if (is_coded(wanted)) continue;
                const auto found = decode(x, native, wanted, chain);
                if (failed(found)) { hr = found; continue; }
            } else if (!convert(x, native, wanted, chain)) continue;
            return use(x, s, i, std::move(chain)), s_ok;
        }
        return hr;
    }
    // Finds a decoder that gives the wanted type itself or through a converter.
    Dword decode(Context& x, const Items& native, const Items& wanted, Chain& chain) {
        const bool sound = native.id(mt_major_type) == major_audio;
        const TypeInfo input{*native.id(mt_major_type), *native.id(mt_subtype)};
        const auto category = sound ? category_audio_decoder : category_video_decoder;
        auto found = find_transforms(x, category, 0, &input, nullptr);
        Dword hr = e_no_codec;
        for (const auto& activate : found) {
            Stage s;
            s.category = category;
            if (!(s.transform = activate_transform(x, *activate))) continue;
            share_device(x, s.transform.get(), &device);
            if (failed(set_input(x, s, native))) continue;
            const auto types = offered_outputs(x, s.transform.get());
            hr = e_media_type;
            const auto direct = std::ranges::find_if(types, [&](const Items& t) { return satisfies(t, wanted); });
            if (direct != types.end() && !failed(set_output(x, s, *direct))) {
                chain.stages.push_back(std::move(s));
                hr = s_ok;
                break;
            }
            for (const auto& t : types) {
                Chain rest;
                if (is_coded(t) || failed(set_output(x, s, t)) || !convert(x, s.out, wanted, rest)) continue;
                chain.stages.push_back(std::move(s));
                chain.stages.push_back(std::move(rest.stages.front()));
                hr = s_ok;
                break;
            }
            if (!failed(hr)) break;
        }
        for (const auto& activate : found) x.core.release(x, *activate);
        return hr;
    }
    bool convert(Context& x, const Items& from, const Items& wanted, Chain& chain) {
        if (is_coded(from) || is_coded(wanted) || options.u32(readwrite_no_converters, 0)) return false;
        const bool sound = from.id(mt_major_type) == major_audio, advanced = options.u32(reader_advanced, 0);
        // The simple converter turns YUV into 32 bit RGB of the same size.
        const auto layout = sound ? std::nullopt : picture_layout(*from.id(mt_subtype));
        const auto subtype = *wanted.id(mt_subtype);
        if (!sound && !advanced &&
            (!options.u32(reader_processing, 0) || !layout || layout->kind == PictureLayout::rgb || (subtype != video_rgb32 && subtype != video_argb32)))
            return false;
        auto s = make_converter(x, from, wanted, !sound && !advanced);
        if (!s) return false;
        share_device(x, s->transform.get(), &device);
        chain.stages.push_back(std::move(*s));
        return true;
    }

    // ---- The source ----------------------------------------------------

    // Follows the events of the source or of one of its streams.
    // The callback may still be under way when the reader goes.
    void listen(Context& x, Va generator, const std::shared_ptr<ReaderStream>& stream = {}) {
        const auto back = make_callback(x, [weak = self(), of = std::weak_ptr(stream), any = !stream](Context& x, Va result) {
            const auto r = weak.lock();
            const auto stream = of.lock();
            if (!r || r->closed || !(stream || any)) return;
            const auto from = Ptr::add(x, stream ? stream->media.get() : r->source.get());
            const Scratch cell(x, 8);
            x.memory.write<Va>(cell, 0);
            if (failed(Dword(x.invoke(from.get(), 5, result, cell)))) return; // it was shut down
            const auto event = Ptr::take(x.memory.read<Va>(cell));
            if (r->closed) return;
            r->alone(x, [&] { return r->heard(x, event.get(), stream.get()), 0; });
            if (!r->closed) r->listen(x, from.get(), stream);
        });
        x.invoke(generator, 4, back.get(), generator);
    }
    void heard(Context& x, Va event, ReaderStream* s) {
        if (closed) return;
        const Scratch cell(x, 32);
        x.invoke(event, 33, cell);
        x.invoke(event, 35, cell + 4);
        const auto [type, status] = x.memory.read<std::array<Dword, 2>>(cell);
        x.memory.write(cell + 8, std::array<Va, 3>{});
        x.invoke(event, 36, cell + 8);
        auto value = read_variant(x, cell + 8);
        x.system("ole32.dll", "PropVariantClear", cell + 8);
        if (closed) return;
        if (failed(status) && type != me_stream_tick) {
            for (auto& o : streams) {
                if (s && o.get() != s) continue;
                o->error = status;
                o->asked = o->stale = 0;
                wake(x, *o);
            }
            return;
        }
        switch (type) {
        case me_new_stream: case me_updated_stream: if (value.unknown) announced(x, std::move(value.unknown)); break;
        case me_stream_started: case me_stream_seeked:
            if (s) s->waits_start = false;
            break;
        case me_media_sample:
            if (!s || !value.unknown) break;
            if (s->asked) --s->asked;
            if (s->stale) --s->stale;
            else if (!s->waits_start) received(x, *s, value.unknown.get());
            pump(x, *s);
            break;
        case me_stream_tick:
            if (!s) break;
            if (s->asked) --s->asked;
            s->ready.push_back({s_ok, s->number, flag_tick, value.type == vt_i8 ? Time(value.raw[0]) : 0, {}});
            wake(x, *s);
            break;
        case me_end_of_stream: {
            if (!s) break;
            std::deque<Ptr> out;
            s->chain.drain(x, out);
            keep(x, *s, out);
            s->ended = true;
            s->asked = s->stale = 0;
            wake(x, *s);
            break;
        }
        default: break;
        }
    }
    void announced(Context& x, Ptr media) {
        const Scratch cell(x, 16);
        if (failed(Dword(x.invoke(media.get(), 8, cell)))) return; // GetStreamDescriptor
        const auto descriptor = Ptr::take(x.memory.read<Va>(cell));
        x.invoke(descriptor.get(), 33, cell);
        const auto id = x.memory.read<Dword>(cell);
        for (auto& s : streams) {
            x.invoke(s->descriptor.get(), 33, cell);
            if (x.memory.read<Dword>(cell) != id) continue;
            const bool known = bool(s->media);
            if (!known) {
                s->media = std::move(media);
                listen(x, s->media.get(), s);
            }
            pump(x, *s);
            return;
        }
    }
    void received(Context& x, ReaderStream& s, Va sample) {
        std::deque<Ptr> out;
        if (const auto hr = s.chain.push(x, sample, out); failed(hr)) s.error = hr;
        keep(x, s, out);
        // A device makes the converter hold samples for it.
        if (device.manager && std::exchange(s.fresh, false))
            for (auto& stage : s.chain.stages) {
                if (!stage.adapts) continue;
                const Scratch cell(x, 8);
                if (failed(Dword(x.invoke(stage.transform.get(), 8, cell)))) continue;
                const auto a = Ptr::take(x.memory.read<Va>(cell));
                set_number(x, a.get(), sa_least_samples, 6);
                if (device.d3d9 || failed(Dword(x.invoke(stage.transform.get(), 10, 0, cell)))) continue;
                const auto of_stream = Ptr::take(x.memory.read<Va>(cell));
                set_number(x, of_stream.get(), sa_bind_flags, 0x400); // for the video encoder
            }
        if (s.error || !out.empty()) wake(x, s);
    }
    static void set_number(Context& x, Va attributes, const Guid& key, Dword value) {
        const Scratch k(x, 16);
        x.memory.write(k, key);
        x.invoke(attributes, 21, k, value); // SetUINT32
    }
    void keep(Context& x, ReaderStream& s, std::deque<Ptr>& samples) {
        const Scratch cell(x, 8);
        for (auto& sample : samples) {
            x.memory.write<Va>(cell, 0);
            const auto hr = Dword(x.invoke(sample.get(), 35, cell));
            Answer a{s_ok, s.number, 0, failed(hr) ? 0 : x.memory.read<Time>(cell), std::move(sample)};
            if (std::exchange(s.chain.changed, false)) {
                a.flags = flag_new_type;
                s.current = s.chain.type()->copy(x);
            }
            s.ready.push_back(std::move(a));
        }
    }

    // Asks the source for a sample when a read has nothing else to wait for.
    void pump(Context& x, ReaderStream& s) {
        while (!closed && s.media && s.selected && !s.ended && !s.error && s.reads > s.ready.size() && s.asked == s.stale) {
            ++s.asked;
            const auto media = Ptr::add(x, s.media.get());
            const auto hr = Dword(x.invoke(media.get(), 9, 0)); // RequestSample
            if (!failed(hr)) return;
            if (s.asked) --s.asked;
            s.error = hr;
            wake(x, s);
        }
    }
    void wake(Context& x, ReaderStream& s) {
        if (callback) while (s.reads && (!s.ready.empty() || s.ended || s.error)) answer_later(x, s);
        else x.set_event(s.arrived);
    }

    // Starts the source, anew when the choice of streams has changed.
    Dword start(Context& x, const Value* position) {
        if (started && !restart && !position) return s_ok;
        for (auto& s : streams) x.invoke(presentation.get(), s->selected ? 35 : 36, s->number);
        const Scratch cells(x, 40);
        x.memory.write(cells, null_guid);
        x.memory.write(cells + 16, std::array<Va, 3>{});
        if (position) write_variant(x, cells + 16, *position);
        restart = false;
        for (auto& s : streams) {
            s->last = 0;
            if (position || !started) {
                s->ended = false;
                s->error = 0;
            }
            if (position) {
                s->ready.clear();
                s->asked = s->stale = 0;
                s->waits_start = bool(s->media) && s->selected;
            }
        }
        const auto hr = Dword(x.invoke(source.get(), 9, presentation.get(), cells, cells + 16));
        if (!failed(hr)) started = true;
        else restart = true;
        return hr;
    }

    // ---- Reading -------------------------------------------------------

    // The stream whose last sample is the oldest.
    ReaderStream* oldest() {
        ReaderStream *found = nullptr, *first = nullptr;
        for (auto& s : streams) {
            if (!s->selected) continue;
            if (!first) first = s.get();
            if (s->ended && s->ready.empty() && s->last == std::numeric_limits<Time>::max()) continue;
            if (!found || s->last < found->last) found = s.get();
        }
        return found ? found : first;
    }
    Answer take(ReaderStream& s) {
        if (!s.ready.empty()) {
            auto a = std::move(s.ready.front());
            s.ready.pop_front();
            s.last = a.time;
            return a;
        }
        if (s.error) return {std::exchange(s.error, 0), s.number, flag_error, 0, {}};
        if (s.ended) s.last = std::numeric_limits<Time>::max();
        return {s_ok, s.number, s.ended ? flag_end : 0u, 0, {}};
    }
    void answer_later(Context& x, ReaderStream& s) {
        --s.reads;
        auto a = std::make_shared<Answer>(take(s));
        run_later(x, answers, [weak = self(), a](Context& x) {
            const auto r = weak.lock();
            if (!r || r->closed) return;
            const auto to = Ptr::add(x, r->callback.get());
            x.invoke(to.get(), 3, a->status, a->stream, a->flags, Va(a->time), a->sample.get());
            a->sample.reset();
        });
    }

    Va ReadSample(Context& x) {
        const auto number = x.u32(1);
        const bool drains = x.u32(2) & 1;
        if (x.u32(2) & ~1u) return e_invalid_arg;
        if (callback) {
            for (unsigned i = 3; i <= 6; ++i) if (x.arg(i)) return e_invalid_arg;
            if (flushing) return e_not_accepting;
        } else if (!x.arg(4) || !x.arg(6)) return e_pointer;
        const auto finish = [&](const Answer& a) -> Va {
            x.put(3, a.stream);
            x.put(4, a.flags);
            x.put(5, a.time);
            if (a.sample) x.add_ref(a.sample.get());
            x.put(6, a.sample.get());
            return a.status;
        };
        ReaderStream* s = nullptr;
        Dword hr = alone(x, [&]() -> Dword {
            s = number == any_stream ? oldest() : find(number);
            if (!s) return number == any_stream ? e_invalid_request : e_stream_number;
            if (!s->selected) return e_invalid_request;
            if (const auto failed_start = start(x, nullptr); failed(failed_start)) return failed_start;
            ++s->reads;
            if (drains) {
                std::deque<Ptr> out;
                s->chain.drain(x, out);
                keep(x, *s, out);
                if (s->ready.empty()) {
                    if (!callback) return s_ok;
                    s->ready.push_back({s_ok, s->number, s->ended ? flag_end : 0u, s->last, {}});
                }
            }
            if (callback) wake(x, *s);
            pump(x, *s);
            return s_ok;
        });
        if (callback) return failed(hr) ? hr : s_ok;
        if (failed(hr)) return finish({hr, s ? s->number : number, flag_error, 0, {}});
        while (true) {
            x.reset_event(s->arrived);
            const auto done = alone(x, [&]() -> bool {
                if (!s->ready.empty() || s->ended || s->error || drains || !s->selected) return true;
                pump(x, *s);
                return !s->ready.empty() || s->error;
            });
            if (done) break;
            x.wait(s->arrived, ~0u);
        }
        --s->reads;
        const auto a = take(*s);
        return finish(a);
    }

    Va SetCurrentPosition(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_invalid_arg;
        if (x.id(1) != null_guid) return e_time_format;
        const auto position = read_variant(x, x.arg(2));
        if (position.type != vt_i8 && position.type != vt_empty) return e_time_format;
        return alone(x, [&]() -> Dword {
            for (auto& s : streams) if (s->reads) return e_invalid_request;
            for (auto& s : streams) s->chain.flush(x);
            return start(x, &position);
        });
    }

    Va Flush(Context& x) {
        const auto number = x.u32(1);
        // A flush keeps new reads out until the callback has heard of it, even one that fails.
        if (callback) flushing = true;
        auto* only = number == any_stream ? nullptr : find(number);
        if (number != any_stream && !only) return e_stream_number;
        alone(x, [&] {
            for (auto& s : streams) {
                if (only && s.get() != only) continue;
                forget(*s);
                s->chain.flush(x);
                if (callback) s->reads = 0;
            }
            return 0;
        });
        if (callback)
            run_later(x, answers, [weak = self(), number = only ? only->number : number](Context& x) {
                const auto r = weak.lock();
                if (!r || r->closed) return;
                r->flushing = false;
                const auto to = Ptr::add(x, r->callback.get());
                x.invoke(to.get(), 4, number);
            });
        return s_ok;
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
        if (x.u32(1) == whole_source) return from(source.get());
        auto* s = find(x.u32(1));
        if (!s) return e_stream_number;
        for (auto stage = s->chain.stages.rbegin(); stage != s->chain.stages.rend(); ++stage)
            if (!stage->hidden) return from(stage->transform.get());
        return e_no_interface;
    }
    Va GetTransformForStream(Context& x) {
        if (!x.arg(4)) return e_pointer;
        x.put(4, Va{});
        auto* s = find(x.u32(1));
        if (!s) return e_stream_number;
        auto index = x.u32(2);
        for (const auto& stage : s->chain.stages) {
            if (stage.hidden || index--) continue;
            x.put(3, stage.category);
            x.add_ref(stage.transform.get());
            x.put(4, stage.transform.get());
            return s_ok;
        }
        return e_index;
    }
    Va SetNativeMediaType(Context& x) {
        if (!x.arg(2)) return e_invalid_arg;
        auto* s = find(x.u32(1));
        if (!s) return e_stream_number;
        const auto wanted = read_items(x, x.arg(2));
        const auto found = std::ranges::find_if(s->native, [&](const Items& t) { return satisfies(t, wanted); });
        if (found == s->native.end()) return e_media_type;
        x.put(3, Dword(0));
        return alone(x, [&] { return use(x, *s, std::size_t(found - s->native.begin()), {}), s_ok; });
    }
    Va AddTransformForStream(Context& x) {
        auto* s = find(x.u32(1));
        if (!s) return e_stream_number;
        if (!x.arg(2)) return e_invalid_arg;
        Stage stage;
        if (!(stage.transform = x.query(x.arg(2), iid_transform))) {
            const auto activate = x.query(x.arg(2), iid_activate);
            if (!activate) return e_no_interface;
            const Scratch c(x, 24);
            x.memory.write(c, iid_transform);
            if (const auto hr = Dword(x.invoke(activate.get(), 33, c, c + 16)); failed(hr)) return hr;
            stage.transform = Ptr::take(x.memory.read<Va>(c + 16));
        }
        return alone(x, [&]() -> Dword {
            if (const auto hr = set_input(x, stage, s->current); failed(hr)) return hr;
            const auto types = offered_outputs(x, stage.transform.get());
            const auto found = std::ranges::find_if(types, [&](const Items& t) { return satisfies(t, s->current); });
            if (types.empty()) return e_media_type;
            if (const auto hr = set_output(x, stage, found == types.end() ? types.front() : *found); failed(hr)) return hr;
            s->chain.stages.push_back(std::move(stage));
            s->current = s->chain.type()->copy(x);
            return s_ok;
        });
    }
    Va RemoveAllTransformsForStream(Context& x) {
        auto* s = find(x.u32(1));
        if (!s) return e_stream_number;
        return alone(x, [&] { return use(x, *s, s->chosen, {}), s_ok; });
    }
    Va GetPresentationAttribute(Context& x) {
        if (!x.arg(2) || !x.arg(3)) return e_pointer;
        if (x.u32(1) == whole_source) {
            if (x.id(2) == reader_characteristics) {
                const Scratch cell(x, 8);
                if (const auto hr = Dword(x.invoke(source.get(), 7, cell)); failed(hr)) return hr;
                write_variant(x, x.arg(3), Value(x.memory.read<Dword>(cell)));
                return s_ok;
            }
            return Dword(x.invoke(presentation.get(), 3, x.arg(2), x.arg(3)));
        }
        auto* s = find(x.u32(1));
        return s ? Va{Dword(x.invoke(s->descriptor.get(), 3, x.arg(2), x.arg(3)))} : Va{e_stream_number};
    }
};
constexpr Method reader_methods[] = {
    MEDIA_METHOD(Reader, GetStreamSelection), MEDIA_METHOD(Reader, SetStreamSelection), MEDIA_METHOD(Reader, GetNativeMediaType),
    MEDIA_METHOD(Reader, GetCurrentMediaType), MEDIA_METHOD(Reader, SetCurrentMediaType), MEDIA_METHOD(Reader, SetCurrentPosition),
    MEDIA_METHOD(Reader, ReadSample), MEDIA_METHOD(Reader, Flush), MEDIA_METHOD(Reader, GetServiceForStream), MEDIA_METHOD(Reader, GetPresentationAttribute),
};
constexpr Interface reader_type{"IMFSourceReader", iid_source_reader, nullptr, reader_methods};
constexpr Method reader_ex_methods[] = {
    MEDIA_METHOD(Reader, SetNativeMediaType), MEDIA_METHOD(Reader, AddTransformForStream), MEDIA_METHOD(Reader, RemoveAllTransformsForStream),
    MEDIA_METHOD(Reader, GetTransformForStream),
};
constexpr Interface reader_ex_type{"IMFSourceReaderEx", iid_source_reader_ex, &reader_type, reader_ex_methods};
std::vector<const Interface*> Reader::interfaces() const { return {&reader_ex_type}; }

// ---- Creation ----------------------------------------------------------

Va read_source(Context& x, Va source, Va attributes, const Guid& id, Va out, bool owned) {
    const auto reader = x.core.make<Reader>();
    if (const auto hr = reader->setup(x, source, attributes, owned); failed(hr)) {
        x.core.release(x, *reader);
        return hr;
    }
    return x.give(out, reader, id);
}
Va from_source(Context& x) {
    if (!x.arg(2)) return e_invalid_arg;
    x.put(2, Va{});
    return x.arg(0) ? read_source(x, x.arg(0), x.arg(1), iid_source_reader, x.arg(2), false) : Va{e_invalid_arg};
}
Va from_stream(Context& x) {
    if (!x.arg(2)) return e_invalid_arg;
    x.put(2, Va{});
    if (!x.arg(0)) return e_invalid_arg;
    Dword type = 0;
    Ptr source;
    if (const auto hr = resolve_stream(x, x.arg(0), u"", resolve_source | resolve_any_content, 0, type, source); failed(hr)) return hr;
    return read_source(x, source.get(), x.arg(1), iid_source_reader, x.arg(2), true);
}
Va from_url(Context& x) {
    if (!x.arg(2)) return e_invalid_arg;
    x.put(2, Va{});
    if (!x.arg(0)) return e_invalid_arg;
    Dword type = 0;
    Ptr source;
    if (const auto hr = resolve_url(x, x.text(x.arg(0), true), resolve_source | resolve_any_content, 0, type, source); failed(hr)) return hr;
    return read_source(x, source.get(), x.arg(1), iid_source_reader, x.arg(2), true);
}

struct Factory : Object {
    std::vector<const Interface*> interfaces() const override;
    Va CreateInstanceFromURL(Context& x) {
        if (!x.arg(5)) return e_pointer;
        x.put(5, Va{});
        const Scratch made(x, 8);
        const bool reads = x.id(1) == class_reader;
        x.memory.write<Va>(made, 0);
        const auto hr = Dword(reads ? x.system("mfreadwrite.dll", "MFCreateSourceReaderFromURL", x.arg(2), x.arg(3), made)
                                    : x.system("mfreadwrite.dll", "MFCreateSinkWriterFromURL", x.arg(2), 0, x.arg(3), made));
        return hand_over(x, hr, made, 4, 5);
    }
    Va CreateInstanceFromObject(Context& x) {
        if (!x.arg(5)) return e_pointer;
        x.put(5, Va{});
        if (!x.arg(2)) return e_invalid_arg;
        const Scratch made(x, 8);
        x.memory.write<Va>(made, 0);
        Dword hr = e_no_interface;
        if (x.id(1) == class_reader) {
            if (const auto source = x.query(x.arg(2), iid_media_source)) hr = Dword(x.system("mfreadwrite.dll", "MFCreateSourceReaderFromMediaSource", source.get(), x.arg(3), made));
            else if (const auto bytes = x.query(x.arg(2), iid_byte_stream)) hr = Dword(x.system("mfreadwrite.dll", "MFCreateSourceReaderFromByteStream", bytes.get(), x.arg(3), made));
        } else if (const auto sink = x.query(x.arg(2), iid_media_sink)) {
            hr = Dword(x.system("mfreadwrite.dll", "MFCreateSinkWriterFromMediaSink", sink.get(), x.arg(3), made));
        } else if (const auto bytes = x.query(x.arg(2), iid_byte_stream)) {
            hr = Dword(x.system("mfreadwrite.dll", "MFCreateSinkWriterFromURL", 0, bytes.get(), x.arg(3), made));
        }
        return hand_over(x, hr, made, 4, 5);
    }
    static Va hand_over(Context& x, Dword hr, Va made, unsigned id, unsigned out) {
        if (failed(hr)) return hr;
        const auto object = Ptr::take(x.memory.read<Va>(made));
        return Dword(x.invoke(object.get(), 0, x.arg(id), x.arg(out)));
    }
};
constexpr Method factory_methods[] = {MEDIA_METHOD(Factory, CreateInstanceFromURL), MEDIA_METHOD(Factory, CreateInstanceFromObject)};
constexpr Interface factory_type{"IMFReadWriteClassFactory", iid_factory, nullptr, factory_methods};
std::vector<const Interface*> Factory::interfaces() const { return {&factory_type}; }

constexpr Class classes[] = {{class_factory, [](Context& x) -> std::shared_ptr<Object> { return x.core.make<Factory>(); }, false}};
constexpr Name rw = "mfreadwrite.dll";
constexpr Export exports[] = {
    {rw, "MFCreateSourceReaderFromByteStream", from_stream}, {rw, "MFCreateSourceReaderFromMediaSource", from_source},
    {rw, "MFCreateSourceReaderFromURL", from_url},
};

} // namespace
} // namespace transmute::win64::media::mf

namespace transmute::win64::media {
std::span<const Export> mf_reader_exports() { return mf::exports; }
std::span<const Class> mf_reader_classes() { return mf::classes; }
} // namespace transmute::win64::media
