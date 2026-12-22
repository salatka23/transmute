#include "win64/media/avi.hpp"
#include "win64/media/ds_capture.hpp"
#include "win64/media/ds_render.hpp"
#include "win64/media/guest_file.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>

// The filters at the end of a graph that makes a file: one puts the streams
// together, the other writes what it gets.
namespace transmute::win64::media::ds {
namespace {

constexpr Guid iid_persist_media_bag = guid(0x5738e040, 0xb67f, 0x11d0, {0xbd, 0x4d, 0x00, 0xa0, 0xc9, 0x11, 0xce, 0x86});
constexpr Guid iid_media_bag = guid(0x6025a880, 0xc0d5, 0x11d0, {0xbd, 0x4e, 0x00, 0xa0, 0xc9, 0x11, 0xce, 0x86});
constexpr Guid iid_property_pages = guid(0xb196b28b, 0xbab4, 0x101a, {0xb6, 0x9c, 0x00, 0xaa, 0x00, 0x34, 0x1d, 0x07});
constexpr Guid iid_persist_stream = guid(0x00000109, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46});
constexpr Word vt_bstr = 8;

std::string narrow(std::u16string_view text) {
    std::string out;
    for (const auto c : text) out.push_back(c < 256 ? char(c) : '?');
    return out;
}
// The text of a VARIANT.
std::optional<std::u16string> text_of(Context& x, Va variant) {
    if (!variant || x.memory.read<Word>(variant) != vt_bstr) return {};
    const auto text = x.memory.read<Va>(variant + 8);
    return text ? x.text(text, true) : std::u16string();
}

// ---- The multiplexer ---------------------------------------------------

struct AviMux;

extern const Interface stream_bag_type;
struct MuxInput : InputPin, StreamControl {
    struct Packet { std::vector<Byte> data; Time time; bool key; };
    avi::Stream stream;
    std::string name;
    std::deque<Packet> waiting;
    std::shared_ptr<Object> own;   // the allocator it offers
    std::uint64_t written{};       // pictures, or bytes of sound
    std::optional<Time> last;      // when what came last began
    explicit MuxInput(std::u16string n) : InputPin(std::move(n)) {}
    AviMux& mux() const;
    std::vector<const Interface*> interfaces() const override {
        return {&pin_type, &input_type, &quality_type, &stream_control_type, &stream_bag_type};
    }
    void closing(Context& x) override {
        if (own) x.core.release(x, *std::exchange(own, nullptr));
        InputPin::closing(x);
    }

    Dword accept(Context&, const Format& f) override {
        if (f.major == major_audio) {
            const auto w = wave_of(f);
            return w && w->align ? s_ok : s_false;
        }
        return f.major == major_video && f.kind == format_video && VideoFormat::parse(f) ? s_ok : s_false;
    }
    Dword joined(Context& x) override;
    void deactivate(Context&) override { flushing = false; }
    Va GetAllocator(Context& x) override {
        if (!x.arg(1)) return e_pointer;
        if (!own) own = make_allocator(x);
        return x.put(1, own->pointer(allocator_type)), x.add_ref(own->pointer(allocator_type)), s_ok;
    }
    Va NotifyAllocator(Context& x) override {
        if (!x.arg(1)) return e_pointer;
        Scratch cell(x, sizeof(Properties));
        read_only = x.u32(2);
        return Dword(x.invoke(x.arg(1), 4, cell)); // samples are only read, whatever they are
    }
    Va GetAllocatorRequirements(Context& x) override {
        if (!x.arg(1)) return e_pointer;
        auto p = x.memory.read<Properties>(x.arg(1));
        p.align = 1, p.prefix = 8; // the header of a chunk
        return x.put(1, p), s_ok;
    }
    Dword receive(Context& x, Va, SampleInfo& info) override;
    Dword end_of_stream(Context& x) override;

    // IPropertyBag: what the file says of the stream.
    Va ReadProperty(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        if (x.text(x.arg(1), true) != u"name" || name.empty()) return e_invalid_arg;
        const std::u16string wide(name.begin(), name.end());
        const auto text = x.task_string(wide);
        x.memory.write(x.arg(2), Va{vt_bstr});
        x.memory.write(x.arg(2) + 8, x.system("oleaut32.dll", "SysAllocString", text));
        x.task_free(text);
        return s_ok;
    }
    Va WriteProperty(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        const auto text = text_of(x, x.arg(2));
        if (x.text(x.arg(1), true) != u"name" || !text) return e_invalid_arg;
        name = narrow(*text);
        return s_ok;
    }
};
constexpr Method stream_bag_methods[] = {{"Read", bound<MuxInput, &MuxInput::ReadProperty>}, {"Write", bound<MuxInput, &MuxInput::WriteProperty>}};
constexpr Interface stream_bag_type{"MuxPropertyBag", iid_property_bag, nullptr, stream_bag_methods};

struct MuxOutput : OutputPin {
    MuxOutput() : OutputPin(u"AVI Out") {}
    AviMux& mux() const;
    Dword accept(Context&, const Format& f) override {
        return (f.major == major_stream || f.major == null_guid) && (f.sub == stream_avi || f.sub == null_guid) ? s_ok : s_false;
    }
    std::vector<Format> formats(Context&) override {
        Format f;
        f.major = major_stream, f.sub = stream_avi;
        return {f};
    }
    void buffers(Properties&) override {}
    // The samples carry memory of their own, as chunks have any size.
    Dword agree(Context& x) override;
    Dword activate(Context&) override { return s_ok; }
    void deactivate(Context&) override {}
};

extern const Interface mux_seeking_type, interleaving_type, config_type, media_bag_type, pages_type;
struct AviMux : Filter, Seeking {
    enum Mode : Dword { none, capture, full, none_buffered };
    std::shared_ptr<MuxOutput> out;
    std::vector<std::shared_ptr<MuxInput>> inputs;
    Dword mode{none}, compatible{};
    std::array<Time, 2> interleaving{second, 0};
    Long master{-1};
    std::map<std::string, std::string> about; // the texts of the INFO list

    std::optional<avi::Writer> writer; // while there is something to complete
    std::uint64_t bytes{};
    Time latest{};
    bool failed_{};
    int busy{};

    void setup(Context& x) {
        class_id = class_avi_mux;
        capabilities = seek_current | seek_duration;
        out = add_pin<MuxOutput>(x);
        more(x);
    }
    void more(Context& x) {
        const auto n = std::to_string(inputs.size() + 1);
        inputs.push_back(add_pin<MuxInput>(x, u"Input " + std::u16string(n.size() < 2 ? u"0" : u"") + std::u16string(n.begin(), n.end())));
    }
    // There is always one to connect.
    void taken(Context& x) { if (std::ranges::all_of(inputs, [](const auto& i) { return i->connected(); })) more(x); }

    std::vector<const Interface*> interfaces() const override {
        return {&filter_type, &interleaving_type, &config_type, &mux_seeking_type, &media_bag_type, &pages_type};
    }

    void rejoin(Context& x, Va pin) {
        if (!graph) return;
        const auto to = Ptr::add(x, graph);
        x.invoke(to.get(), 8, pin); // Reconnect
    }

    // ---- States ----

    Dword pausing(Context& x, State from) override {
        if (from != State::stopped) return s_ok;
        duration = current = 0;
        latest = 0, bytes = 0, failed_ = false;
        for (const auto& i : inputs) {
            i->waiting.clear();
            i->written = 0, i->last.reset();
            if (!i->connected()) continue;
            describe(*i);
            if (const auto s = x.query(i->peer.get(), iid_seeking)) {
                Scratch cells(x, 16);
                if (!failed(Dword(x.invoke(s.get(), 15, cells, cells + 8)))) {
                    const auto [begin, end] = x.memory.read<std::array<Time, 2>>(cells);
                    if (end != endless) duration = std::max(duration, end - begin);
                }
            }
        }
        if (out->connected()) writer.emplace();
        return s_ok;
    }
    void stopping(Context& x) override {
        while (busy) x.sleep(1);
        complete(x);
    }
    void describe(MuxInput& i) {
        auto& s = i.stream = {};
        s.name = i.name;
        s.header.quality = 0xffffffff;
        if (const auto w = i.format.major == major_audio ? wave_of(i.format) : std::nullopt) {
            s.format = w->bytes();
            s.header.type = avi::type_audio;
            s.header.sample_size = s.header.scale = w->align;
            s.header.rate = w->average;
            return;
        }
        const auto v = *VideoFormat::parse(i.format);
        s.format = v.header();
        s.header.type = avi::type_video;
        s.header.handler = v.bitmap.compression == bi_rgb || v.bitmap.compression == bi_bitfields ? fourcc('D', 'I', 'B', ' ') : v.bitmap.compression;
        s.header.scale = Dword(v.frame_time > 0 && v.frame_time <= 0xffffffff ? v.frame_time : second / 25);
        s.header.rate = Dword(second);
        s.header.frame = {0, 0, std::int16_t(v.bitmap.width), std::int16_t(rows(v.bitmap))};
    }

    // ---- Writing ----

    // Data goes on as samples, whose times are places in the file.
    avi::WriteAt sending(Context& x) {
        return [this, &x](std::uint64_t at, std::span<const Byte> data) {
            const auto sample = make_sample(x, data);
            SampleInfo info;
            info.start = Time(at), info.stop = Time(at + data.size());
            describe_sample(x, sample.get(), info);
            bytes = std::max(bytes, at + data.size());
            return out->deliver(x, sample.get()) == s_ok;
        };
    }
    // The headers and the index are for a stream, as the graph may have stopped.
    void complete(Context& x) {
        if (!writer) return;
        auto w = std::move(*writer);
        writer.reset();
        avi::File file;
        file.header.flags = 0x10 | (mode == capture || mode == full ? 0x100 : 0) | 0x800; // AVIF_HASINDEX, _ISINTERLEAVED, _TRUSTCKTYPE
        for (const auto& i : inputs) {
            if (!i->connected()) continue;
            auto s = i->stream;
            const bool video = s.header.type == avi::type_video;
            s.header.length = Dword(video ? i->written : i->written / std::max<Dword>(1, s.header.sample_size));
            for (const auto& c : s.chunks) s.header.buffer_size = std::max(s.header.buffer_size, c.size);
            file.header.buffer_size = std::max(file.header.buffer_size, s.header.buffer_size + 8);
            if (video && !file.header.width) {
                file.header.frame_time = Dword(s.header.scale / 10);
                file.header.frames = Dword(i->written);
                file.header.width = Dword(s.header.frame[2]), file.header.height = Dword(s.header.frame[3]);
            }
            file.streams.push_back(std::move(s));
        }
        if (!about.empty()) {
            std::vector<Byte> list{'I', 'N', 'F', 'O'};
            for (const auto& [id, text] : about) {
                list.insert(list.end(), id.begin(), id.end());
                const auto size = Dword(text.size() + 1);
                for (int k = 0; k < 4; ++k) list.push_back(Byte(size >> 8 * k));
                list.insert(list.end(), text.begin(), text.end());
                list.resize(list.size() + 1 + size % 2);
            }
            file.data[fourcc('L', 'I', 'S', 'T')] = std::move(list);
        }
        const auto stream = out->sink ? x.query(out->sink.get(), iid_stream) : Ptr();
        if (!stream) {
            w.finish(sending(x), file);
            return;
        }
        w.finish([&](std::uint64_t at, std::span<const Byte> data) {
            Scratch copy(x, data.size() + 8);
            x.memory.write(copy, data.data(), data.size());
            bytes = std::max(bytes, at + data.size());
            return !failed(Dword(x.invoke(stream.get(), 5, at, 0, 0))) && !failed(Dword(x.invoke(stream.get(), 4, copy, data.size(), copy + data.size())));
        }, file);
    }

    bool write(Context& x, MuxInput& i, std::span<const Byte> data, bool key) {
        const auto index = unsigned(std::ranges::count_if(inputs.begin(), std::ranges::find(inputs, &i, &std::shared_ptr<MuxInput>::get),
                                                          [](const auto& other) { return other->connected(); }));
        return writer && writer->add(sending(x), index, i.stream, data, key);
    }
    bool write(Context& x, MuxInput& i, const MuxInput::Packet& p) {
        const auto& h = i.stream.header;
        if (h.type == avi::type_video) {
            // Empty chunks stand for pictures that did not come, so that the rest keeps its time.
            constexpr std::uint64_t most = 100'000;
            const auto place = std::uint64_t(std::llround(double(std::max(p.time, Time{})) / double(h.scale)));
            for (std::uint64_t n = 0; i.written < place && n < most; ++n, ++i.written) if (!write(x, i, {}, false)) return false;
            ++i.written;
        } else {
            // Sound that begins later than the rest is moved.
            if (!i.written && p.time > 0) i.stream.header.start = Dword(double(p.time) / double(second) * h.rate / h.scale);
            i.written += p.data.size();
        }
        return write(x, i, p.data, p.key);
    }
    // Writes what waits, oldest first, as long as no stream is left out.
    bool drain(Context& x) {
        constexpr std::size_t limit = 64 << 20;
        while (!failed_) {
            MuxInput* oldest{};
            bool missing{};
            std::size_t held{};
            for (const auto& i : inputs) {
                if (!i->connected()) continue;
                for (const auto& p : i->waiting) held += p.data.size();
                if (i->waiting.empty()) missing |= !i->ended;
                else if (!oldest || i->waiting.front().time < oldest->waiting.front().time) oldest = i.get();
            }
            if (!oldest || (missing && held < limit)) break;
            const auto p = std::move(oldest->waiting.front());
            oldest->waiting.pop_front();
            if (!write(x, *oldest, p)) failed_ = true;
        }
        return !failed_;
    }

    Dword receive(Context& x, MuxInput& i, const SampleInfo& info) {
        if (!writer) return out->connected() ? s_false : s_ok;
        if (!i.passes(x, *this, i.Object::pointer(pin_type), info.start)) return s_ok;
        // One stream at a time.
        while (busy) x.sleep(1);
        if (!writer) return s_false;
        const auto keep = shared_from_this();
        ++busy;
        const auto step = i.stream.header.type == avi::type_video ? Time(i.stream.header.scale) : Time{};
        const auto time = info.start.value_or(i.last ? *i.last + step : Time{});
        i.last = time;
        latest = std::max(latest, info.stop.value_or(time));
        i.waiting.push_back({read_array<Byte>(x.memory, info.data, info.size), time, info.sync});
        bool good = true;
        if (mode == capture || mode == full) good = drain(x);
        else if (!failed_) good = write(x, i, std::exchange(i.waiting, {}).front());
        --busy;
        if (good) return s_ok;
        failed_ = true;
        notify(x, ec_error_abort, e_fail);
        return e_fail;
    }
    void end(Context& x) {
        while (busy) x.sleep(1);
        const auto keep = shared_from_this();
        ++busy;
        if (writer && !failed_) drain(x);
        const bool all = std::ranges::all_of(inputs, [](const auto& i) { return !i->connected() || i->ended; });
        if (all) {
            complete(x);
            out->deliver_end(x);
        }
        --busy;
    }

    // ---- IMediaSeeking: how far it is ----

    std::optional<double> unit(const Guid& f) const override { return f == time_media || f == time_bytes ? std::optional(1.0) : std::nullopt; }
    Va GetDuration(Context& x) { return x.put(1, time_format == time_bytes ? Time(bytes) : std::max(duration, latest)) ? s_ok : e_pointer; }
    Va GetCurrentPosition(Context& x) { return x.put(1, time_format == time_bytes ? Time(bytes) : latest) ? s_ok : e_pointer; }
    // These two never say no.
    Va CheckCapabilities(Context& x) { return failed(Dword(Seeking::CheckCapabilities(x))) && !x.arg(1) ? e_pointer : s_ok; }
    Va IsUsingTimeFormat(Context& x) {
        const auto hr = Dword(Seeking::IsUsingTimeFormat(x));
        return hr == s_false && x.id(1) == time_bytes ? s_ok : hr;
    }
    Va GetStopPosition(Context&) { return e_not_impl; }
    Va ConvertTimeFormat(Context&) { return e_not_impl; }
    Va SetPositions(Context&) { return e_not_impl; }
    Va GetPositions(Context&) { return e_not_impl; }
    Va GetAvailable(Context&) { return e_not_impl; }
    Va SetRate(Context&) { return e_not_impl; }
    Va GetRate(Context&) { return e_not_impl; }

    // ---- IConfigInterleaving, IConfigAviMux ----

    Va SetMode(Context& x) {
        if (x.u32(1) > none_buffered) return e_invalid_arg;
        if (state != State::stopped) return e_wrong_state;
        mode = x.u32(1);
        if (out->connected()) rejoin(x, out->Object::pointer(pin_type));
        return s_ok;
    }
    Va GetMode(Context& x) { return x.put(1, mode) ? s_ok : e_pointer; }
    Va SetInterleaving(Context& x) {
        for (unsigned i = 0; i < 2; ++i) if (x.arg(i + 1)) interleaving[i] = x.memory.read<Time>(x.arg(i + 1));
        return s_ok;
    }
    Va GetInterleaving(Context& x) { return x.put(1, interleaving[0]), x.put(2, interleaving[1]), s_ok; }
    Va SetMasterStream(Context& x) {
        if (x.i32(1) < -1 || x.i32(1) >= Long(inputs.size())) return e_invalid_arg;
        return master = x.i32(1), s_ok;
    }
    Va GetMasterStream(Context& x) { return x.put(1, master) ? s_ok : e_pointer; }
    Va SetOutputCompatibilityIndex(Context& x) { return compatible = x.u32(1), s_ok; }
    Va GetOutputCompatibilityIndex(Context& x) { return x.put(1, compatible) ? s_ok : e_pointer; }

    // ---- IPersistMediaPropertyBag: title, author and so on ----

    static bool is_text(const std::string& name) { return name.size() == 9 && name.starts_with("INFO/"); }
    Va InitMediaBag(Context&) { return about.clear(), s_ok; }
    Va LoadMediaBag(Context& x) {
        const auto bag = x.query(x.arg(1), iid_media_bag);
        if (!bag) return e_no_interface;
        Scratch cells(x, 48);
        for (Dword n = 0; n < 1000; ++n) {
            x.memory.write(cells, std::array<Va, 6>{});
            if (Dword(x.invoke(bag.get(), 5, n, cells, cells + 24)) != s_ok) break;
            const auto name = text_of(x, cells), value = text_of(x, cells + 24);
            if (name && value && is_text(narrow(*name))) about[narrow(*name).substr(5)] = narrow(*value);
            x.system("oleaut32.dll", "VariantClear", cells);
            x.system("oleaut32.dll", "VariantClear", cells + 24);
        }
        return s_ok;
    }
    Va SaveMediaBag(Context& x) {
        const auto bag = Ptr::add(x, x.arg(1));
        if (!bag) return e_pointer;
        const auto all = about;
        for (const auto& [id, value] : all) {
            Scratch variant(x, 24);
            const auto name = x.task_string(u"INFO/" + std::u16string(id.begin(), id.end())), text = x.task_string(std::u16string(value.begin(), value.end()));
            x.memory.write(variant, std::array<Va, 2>{vt_bstr, x.system("oleaut32.dll", "SysAllocString", text)});
            const auto hr = Dword(x.invoke(bag.get(), 4, name, variant));
            x.system("oleaut32.dll", "VariantClear", variant);
            x.task_free(name), x.task_free(text);
            if (failed(hr)) return hr;
        }
        return s_ok;
    }
    Va GetPages(Context& x) { return x.put(1, std::array<Va, 2>{}) ? s_ok : e_pointer; } // it has none
};
AviMux& MuxInput::mux() const { return static_cast<AviMux&>(filter()); }
AviMux& MuxOutput::mux() const { return static_cast<AviMux&>(filter()); }

Dword MuxInput::joined(Context& x) { return mux().taken(x), s_ok; }
Dword MuxInput::receive(Context& x, Va, SampleInfo& info) { return mux().receive(x, *this, info); }
Dword MuxInput::end_of_stream(Context& x) { return mux().end(x), s_ok; }

Dword MuxOutput::agree(Context& x) {
    Scratch cell(x, 32);
    x.invoke(sink.get(), 5, cell);
    const auto a = Ptr::take(make_allocator(x)->pointer(allocator_type));
    x.memory.write(cell, Properties{32, 0, 1, 0});
    if (const auto hr = Dword(x.invoke(a.get(), 3, cell, cell + 16)); failed(hr)) return hr;
    if (const auto hr = Dword(x.invoke(sink.get(), 4, a.get(), 1)); failed(hr)) return hr;
    allocator = Ptr::add(x, a.get());
    // Those before learn how much room the headers of chunks take.
    const auto all = mux().inputs;
    for (const auto& i : all) if (i->connected()) mux().rejoin(x, i->Object::pointer(pin_type));
    return s_ok;
}

constexpr Method mux_seeking_methods[] = {
    MEDIA_METHOD(Seeking, GetCapabilities), MEDIA_METHOD(AviMux, CheckCapabilities), MEDIA_METHOD(Seeking, IsFormatSupported), MEDIA_METHOD(Seeking, QueryPreferredFormat),
    MEDIA_METHOD(Seeking, GetTimeFormat), MEDIA_METHOD(AviMux, IsUsingTimeFormat), MEDIA_METHOD(Seeking, SetTimeFormat), MEDIA_METHOD(AviMux, GetDuration),
    MEDIA_METHOD(AviMux, GetStopPosition), MEDIA_METHOD(AviMux, GetCurrentPosition), MEDIA_METHOD(AviMux, ConvertTimeFormat), MEDIA_METHOD(AviMux, SetPositions),
    MEDIA_METHOD(AviMux, GetPositions), MEDIA_METHOD(AviMux, GetAvailable), MEDIA_METHOD(AviMux, SetRate), MEDIA_METHOD(AviMux, GetRate), MEDIA_METHOD(Seeking, GetPreroll)};
constexpr Interface mux_seeking_type{"MuxSeeking", iid_seeking, nullptr, mux_seeking_methods};
constexpr Method interleaving_methods[] = {{"put_Mode", bound<AviMux, &AviMux::SetMode>}, {"get_Mode", bound<AviMux, &AviMux::GetMode>},
                                           {"put_Interleaving", bound<AviMux, &AviMux::SetInterleaving>}, {"get_Interleaving", bound<AviMux, &AviMux::GetInterleaving>}};
constexpr Interface interleaving_type{"IConfigInterleaving", guid(0xbee3d220, 0x157b, 0x11d0, {0xbd, 0x23, 0x00, 0xa0, 0xc9, 0x11, 0xce, 0x86}), nullptr,
                                      interleaving_methods};
constexpr Method config_methods[] = {MEDIA_METHOD(AviMux, SetMasterStream), MEDIA_METHOD(AviMux, GetMasterStream), MEDIA_METHOD(AviMux, SetOutputCompatibilityIndex),
                                     MEDIA_METHOD(AviMux, GetOutputCompatibilityIndex)};
constexpr Interface config_type{"IConfigAviMux", guid(0x5acd6aa0, 0xf482, 0x11ce, {0x8b, 0x67, 0x00, 0xaa, 0x00, 0xa3, 0xf1, 0xa6}), nullptr, config_methods};
constexpr Method media_bag_methods[] = {{"GetClassID", bound<Filter, &Filter::GetClassID>}, {"InitNew", bound<AviMux, &AviMux::InitMediaBag>},
                                        {"Load", bound<AviMux, &AviMux::LoadMediaBag>}, {"Save", bound<AviMux, &AviMux::SaveMediaBag>}};
constexpr Interface media_bag_type{"IPersistMediaPropertyBag", iid_persist_media_bag, nullptr, media_bag_methods};
constexpr Method pages_methods[] = {MEDIA_METHOD(AviMux, GetPages)};
constexpr Interface pages_type{"MuxPropertyPages", iid_property_pages, nullptr, pages_methods};

// ---- The file writer ---------------------------------------------------

struct FileWriter;

// The file as an IStream, for filters that go back to complete it. It opens
// the file for itself, as the writer may have stopped by then.
extern const Interface file_stream_type;
struct FileStream : Object {
    std::u16string path;
    GuestFile file;
    std::uint64_t at{};
    std::vector<const Interface*> interfaces() const override { return {&file_stream_type}; }
    void closing(Context& x) override { file.close(x); }
    bool ready(Context& x) { return file || file.open(x, path, GuestFile::read | GuestFile::write, 3, GuestFile::open_always); }

    Va Read(Context& x) {
        if (!x.arg(1)) return 0x80030009; // STG_E_INVALIDPOINTER
        if (!ready(x)) return e_fail;
        const auto data = file.bytes(x, at, x.u32(2));
        x.memory.write(x.arg(1), data.data(), data.size());
        at += data.size();
        x.put(3, Dword(data.size()));
        return s_ok;
    }
    Va Write(Context& x) {
        if (!x.arg(1)) return 0x80030009;
        const auto data = read_array<Byte>(x.memory, x.arg(1), x.u32(2));
        const bool good = ready(x) && file.write_at(x, at, data);
        if (good) at += data.size();
        x.put(3, good ? Dword(data.size()) : 0);
        return good ? s_ok : 0x8003001d; // STG_E_WRITEFAULT
    }
    Va Seek(Context& x) {
        const auto by = std::int64_t(x.arg(1));
        const auto from = x.u32(2);
        if (from > 2 || !ready(x)) return e_invalid_arg;
        const auto to = by + (from == 0 ? 0 : std::int64_t(from == 1 ? at : file.size(x)));
        if (to < 0) return e_invalid_arg;
        at = std::uint64_t(to);
        x.put(3, at);
        return s_ok;
    }
    Va Missing(Context&) { return e_not_impl; }
    Va Commit(Context&) { return s_ok; }
};
constexpr Method file_stream_methods[] = {MEDIA_METHOD(FileStream, Read), MEDIA_METHOD(FileStream, Write), MEDIA_METHOD(FileStream, Seek),
                                          {"SetSize", bound<FileStream, &FileStream::Missing>}, {"CopyTo", bound<FileStream, &FileStream::Missing>},
                                          MEDIA_METHOD(FileStream, Commit), {"Revert", bound<FileStream, &FileStream::Missing>},
                                          {"LockRegion", bound<FileStream, &FileStream::Missing>}, {"UnlockRegion", bound<FileStream, &FileStream::Missing>},
                                          {"Stat", bound<FileStream, &FileStream::Missing>}, {"Clone", bound<FileStream, &FileStream::Missing>}};
constexpr Interface file_stream_type{"FileWriterStream", iid_stream, nullptr, file_stream_methods};

struct WriterInput : InputPin {
    WriterInput() : InputPin(u"in") {}
    FileWriter& writer() const;
    Va query_other(Context& x, const Guid& id, Va result) override;
    Dword accept(Context&, const Format& f) override;
    std::optional<Properties> requirements() override { return Properties{0, 0, 512, 0}; }
    Va GetAllocator(Context&) override { return e_invalid_arg; } // it is for the other side to have one
    Dword receive(Context& x, Va sample, SampleInfo& info) override;
    Dword end_of_stream(Context& x) override;
};

extern const Interface sink_type, writer_flags_type, writer_stream_type;
struct FileWriter : Filter {
    std::shared_ptr<WriterInput> in;
    std::u16string path;
    std::optional<Format> wanted;
    Dword mode{}; // AM_FILE_OVERWRITE
    GuestFile file;
    std::uint64_t next{};
    int busy{};

    void setup(Context& x) {
        class_id = class_file_writer;
        in = add_pin<WriterInput>(x);
    }
    void closing(Context& x) override {
        file.close(x);
        Filter::closing(x);
    }
    std::vector<const Interface*> interfaces() const override { return {&filter_type, &sink_type, &writer_flags_type, &writer_stream_type}; }

    Dword pausing(Context& x, State from) override {
        if (from != State::stopped || !in->connected()) return s_ok;
        if (path.empty()) return Stop(x), e_unexpected;
        next = 0;
        if (file.open(x, path, GuestFile::write, 3, mode & 1 ? GuestFile::create_always : GuestFile::open_always)) return s_ok;
        const auto error = file.error();
        return Stop(x), 0x80070000 | error;
    }
    Dword running(Context& x) override { return finish(x), s_ok; }
    void stopping(Context& x) override {
        while (busy) x.sleep(1);
        file.close(x);
    }
    // Without an allocator there is none to decommit, which only shows here.
    Dword stopped(Context&) override { return in->connected() && !in->allocator ? e_no_allocator : s_ok; }
    void finish(Context& x) { if (in->ended && state == State::running) notify(x, ec_complete, s_ok, Object::pointer(filter_type)); }

    // The times of a sample are where its data goes, which may be more than it says it has.
    Dword receive(Context& x, Va sample, const SampleInfo& info) {
        if (!file) return e_unexpected;
        const auto keep = shared_from_this();
        ++busy;
        const auto at = info.start ? std::uint64_t(std::max(*info.start, Time{})) : next;
        auto size = std::uint64_t(info.size);
        if (info.start && info.stop) size = std::min(std::uint64_t(std::max(*info.stop - *info.start, Time{})), std::uint64_t(Dword(x.invoke(sample, 4))));
        const bool good = file.write_at(x, at, read_array<Byte>(x.memory, info.data, std::size_t(size)));
        next = at + size;
        --busy;
        if (good) return s_ok;
        notify(x, ec_error_abort, 0x80070070); // the disk is full
        return e_fail;
    }

    // ---- IFileSinkFilter2 ----

    Va SetFileName(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (state != State::stopped) return e_wrong_state;
        path = x.text(x.arg(1), true);
        wanted.reset();
        if (x.arg(2)) wanted = Format::read(x.memory, x.arg(2));
        return s_ok;
    }
    Va GetCurFile(Context& x) {
        if (!x.arg(1)) return e_pointer;
        x.put(1, path.empty() ? Va{} : x.task_string(path));
        if (x.arg(2)) (in->connected() ? in->format : wanted.value_or(Format{})).write(x, x.arg(2));
        return s_ok;
    }
    Va SetMode(Context& x) {
        if (x.u32(1) > 1) return e_invalid_arg;
        return mode = x.u32(1), s_ok;
    }
    Va GetMode(Context& x) { return x.put(1, mode) ? s_ok : e_pointer; }
    Va GetMiscFlags(Context&) { return 1; } // AM_FILTER_MISC_FLAGS_IS_RENDERER

    // ---- IPersistStream: the name of the file ----

    Va IsDirty(Context&) { return s_false; }
    Va LoadStream(Context& x) {
        const auto stream = Ptr::add(x, x.arg(1));
        if (!stream) return e_pointer;
        Scratch cells(x, 8);
        if (failed(Dword(x.invoke(stream.get(), 3, cells, 4, cells + 4))) || x.memory.read<Dword>(cells + 4) != 4) return e_fail;
        const auto size = x.memory.read<Dword>(cells);
        if (size > 32768) return e_fail;
        Scratch text(x, 2 * size + 8);
        if (size && (failed(Dword(x.invoke(stream.get(), 3, text, 2 * size, cells + 4))) || x.memory.read<Dword>(cells + 4) != 2 * size)) return e_fail;
        path.resize(size);
        x.memory.read(text, path.data(), 2 * size);
        return s_ok;
    }
    Va SaveStream(Context& x) {
        const auto stream = Ptr::add(x, x.arg(1));
        if (!stream) return e_pointer;
        Scratch data(x, 4 + 2 * path.size());
        x.memory.write(data, Dword(path.size()));
        x.memory.write(data + 4, path.data(), 2 * path.size());
        return Dword(x.invoke(stream.get(), 4, data, 4 + 2 * path.size(), 0));
    }
    Va GetSizeMax(Context& x) { return x.put(1, std::uint64_t(4 + 2 * path.size())) ? s_ok : e_pointer; }
};
FileWriter& WriterInput::writer() const { return static_cast<FileWriter&>(filter()); }
Va WriterInput::query_other(Context& x, const Guid& id, Va result) {
    if (id != iid_stream || writer().path.empty()) return e_no_interface;
    const auto s = x.core.make<FileStream>();
    s->path = writer().path;
    return x.give(result, s, file_stream_type);
}
Dword WriterInput::accept(Context&, const Format& f) {
    const auto& w = writer();
    if (w.path.empty()) return s_ok;
    if (w.wanted && w.wanted->major != null_guid) return f.matches(*w.wanted) ? s_ok : s_false;
    return f.major == major_stream ? s_ok : s_false;
}
Dword WriterInput::receive(Context& x, Va sample, SampleInfo& info) { return writer().receive(x, sample, info); }
Dword WriterInput::end_of_stream(Context& x) { return writer().finish(x), s_ok; }

constexpr Method sink_methods[] = {MEDIA_METHOD(FileWriter, SetFileName), MEDIA_METHOD(FileWriter, GetCurFile)};
constexpr Interface sink1_type{"IFileSinkFilter", guid(0xa2104830, 0x7c70, 0x11cf, {0x8b, 0xce, 0x00, 0xaa, 0x00, 0xa3, 0xf1, 0xa6}), nullptr, sink_methods};
constexpr Method sink2_methods[] = {MEDIA_METHOD(FileWriter, SetMode), MEDIA_METHOD(FileWriter, GetMode)};
constexpr Interface sink_type{"IFileSinkFilter2", guid(0x00855b90, 0xce1b, 0x11d0, {0xbd, 0x4f, 0x00, 0xa0, 0xc9, 0x11, 0xce, 0x86}), &sink1_type, sink2_methods};
constexpr Method writer_flags_methods[] = {MEDIA_METHOD(FileWriter, GetMiscFlags)};
constexpr Interface writer_flags_type{"WriterMiscFlags", iid_misc_flags, nullptr, writer_flags_methods};
constexpr Method writer_stream_methods[] = {{"GetClassID", bound<Filter, &Filter::GetClassID>}, MEDIA_METHOD(FileWriter, IsDirty), {"Load", bound<FileWriter, &FileWriter::LoadStream>},
                                            {"Save", bound<FileWriter, &FileWriter::SaveStream>}, MEDIA_METHOD(FileWriter, GetSizeMax)};
constexpr Interface writer_stream_type{"WriterPersistStream", iid_persist_stream, nullptr, writer_stream_methods};

} // namespace

std::span<const Class> ds_mux_classes() {
    static constexpr Class classes[] = {{class_avi_mux,
                                         [](Context& x) -> std::shared_ptr<Object> {
                                             auto m = x.core.make<AviMux>();
                                             m->setup(x);
                                             return m;
                                         }},
                                        {class_file_writer, [](Context& x) -> std::shared_ptr<Object> {
                                             auto w = x.core.make<FileWriter>();
                                             w->setup(x);
                                             return w;
                                         }}};
    return classes;
}

} // namespace transmute::win64::media::ds
