#include "win64/media/avifile.hpp"

#include "win64/media/audio_codec.hpp"
#include "win64/media/avi.hpp"
#include "win64/media/dialog.hpp"
#include "win64/media/guest_file.hpp"
#include "win64/media/vfw.hpp"
#include "win64/media/video_codec.hpp"
#include "win64/runtime/text.hpp"

#include <algorithm>
#include <cmath>

// AVIFile, avifil32: files, their streams, and streams made of other streams.
namespace transmute::win64::media {
namespace {

constexpr Dword unsupported = avi_error(101), bad_format = avi_error(102), bad_param = avi_error(106), bad_size = avi_error(107),
                file_read = avi_error(109), file_write = avi_error(110), file_open = avi_error(111), compressor = avi_error(112),
                no_compressor = avi_error(113), read_only = avi_error(114), no_data = avi_error(115), small_buffer = avi_error(116),
                user_abort = avi_error(198);
constexpr Guid avi_guid(Dword n) { return guid(n, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}); }
constexpr Guid class_avi = avi_guid(0x20000), class_wave = avi_guid(0x20003);

struct FileInfo { // AVIFILEINFO, up to the type
    Dword max_rate{}, flags{}, caps{}, streams{}, buffer_size{}, width{}, height{}, scale{}, rate{}, length{}, edits{};
};
struct FileInfoW : FileInfo { char16_t type[64]{}; };
static_assert(sizeof(FileInfoW) == 172);

struct Options { // AVICOMPRESSOPTIONS
    Dword type, handler, key_every, quality, rate, flags;
    Va format;
    Dword format_size, padding;
    Va params;
    Dword params_size, interleave;
};
static_assert(sizeof(Options) == 56);

// Copies a value of variable size to the guest, which gives the size of its
// buffer in the cell at `size` and gets the real one there.
Dword put_sized(Context& x, Va out, Va size, std::span<const Byte> data) {
    if (!size) return bad_param;
    const auto room = std::max(0, x.memory.read<Long>(size));
    x.memory.write<Long>(size, Long(data.size()));
    if (!out) return s_ok;
    x.memory.write(out, data.data(), std::min<std::size_t>(room, data.size()));
    return std::size_t(room) < data.size() ? small_buffer : s_ok;
}

// ---- The interfaces ----------------------------------------------------

struct StreamFace {
    virtual ~StreamFace() = default;
    virtual StreamInfoW info(Context&) = 0;
    virtual Dword format(Context&, Long /*position*/, std::vector<Byte>&) { return unsupported; }
    virtual Dword set_format(Context&, Long, std::span<const Byte>) { return unsupported; }
    // Reads into guest memory, or only finds the size without a buffer.
    virtual Dword read(Context&, Long start, Long samples, Va buffer, Long size, Long& bytes, Long& count) = 0;
    virtual Dword write(Context&, Long /*start*/, Long /*samples*/, std::span<const Byte>, Dword /*flags*/, Long& /*count*/) { return unsupported; }
    virtual Long find(Context&, Long position, Dword flags) = 0;
    virtual Dword data(Context&, Dword, std::vector<Byte>&) { return no_data; }
    virtual Dword set_data(Context&, Dword, std::span<const Byte>) { return unsupported; }
    virtual Dword set_info(Context&, const StreamInfoW&) { return unsupported; }

    Va Create(Context&) { return unsupported; }
    Va Info(Context& x) {
        if (!x.arg(1)) return bad_param;
        const auto i = info(x);
        x.memory.write(x.arg(1), &i, std::clamp<Long>(x.i32(2), 0, sizeof(i)));
        return std::size_t(std::max(0, x.i32(2))) < sizeof(i) ? small_buffer : s_ok;
    }
    Va FindSample(Context& x) { return Va(std::int64_t(find(x, x.i32(1), x.u32(2)))); }
    Va ReadFormat(Context& x) {
        std::vector<Byte> f;
        if (const auto hr = format(x, x.i32(1), f)) return hr;
        return put_sized(x, x.arg(2), x.arg(3), f);
    }
    Va SetFormat(Context& x) {
        if (!x.arg(2) || x.i32(3) <= 0) return bad_param;
        return set_format(x, x.i32(1), read_array<Byte>(x.memory, x.arg(2), x.u32(3)));
    }
    Va Read(Context& x) {
        Long bytes = 0, count = 0;
        const auto hr = read(x, x.i32(1), x.i32(2), x.arg(3), x.i32(4), bytes, count);
        x.put(5, bytes);
        x.put(6, count);
        return hr;
    }
    Va Write(Context& x) {
        Long count = 0;
        const auto size = std::max(0, x.i32(4));
        const auto hr = write(x, x.i32(1), x.i32(2), read_array<Byte>(x.memory, x.arg(3), std::size_t(size)), x.u32(5), count);
        x.put(6, count);
        x.put(7, hr ? 0 : size);
        return hr;
    }
    Va ReadData(Context& x) {
        std::vector<Byte> d;
        if (const auto hr = data(x, x.u32(1), d)) return hr;
        return put_sized(x, x.arg(2), x.arg(3), d);
    }
    Va WriteData(Context& x) {
        if (!x.arg(2) || x.i32(3) < 0) return bad_param;
        return set_data(x, x.u32(1), read_array<Byte>(x.memory, x.arg(2), x.u32(3)));
    }
    Va SetInfo(Context& x) {
        if (x.i32(2) < Long(sizeof(StreamInfoW))) return bad_size;
        return set_info(x, x.memory.read<StreamInfoW>(x.arg(1)));
    }
};

struct FileFace {
    virtual ~FileFace() = default;
    virtual Va Info(Context&) = 0;
    virtual Va GetStream(Context&) = 0;
    virtual Va CreateStream(Context&) { return read_only; }
    virtual Va WriteData(Context&) { return read_only; }
    virtual Va ReadData(Context&) { return no_data; }
    virtual Va EndRecord(Context&) { return s_ok; }
};

struct PersistFace {
    virtual ~PersistFace() = default;
    virtual Guid class_id() const = 0;
    virtual Dword load(Context&, const std::u16string& path, Dword mode) = 0;
    std::u16string path;

    Va GetClassID(Context& x) { return x.put(1, class_id()) ? s_ok : e_pointer; }
    Va IsDirty(Context&) { return s_false; }
    Va Load(Context& x) {
        if (!x.arg(1)) return e_pointer;
        return load(x, x.call.wide(x.arg(1)), x.u32(2));
    }
    Va GetCurFile(Context& x) {
        if (!x.arg(1)) return e_pointer;
        x.memory.write<Va>(x.arg(1), path.empty() ? 0 : x.task_string(path));
        return path.empty() ? s_false : s_ok;
    }
};

constexpr Method stream_methods[] = {
    MEDIA_METHOD(StreamFace, Create), MEDIA_METHOD(StreamFace, Info), MEDIA_METHOD(StreamFace, FindSample),
    MEDIA_METHOD(StreamFace, ReadFormat), MEDIA_METHOD(StreamFace, SetFormat), MEDIA_METHOD(StreamFace, Read),
    MEDIA_METHOD(StreamFace, Write), {"Delete", [](Object&, Context&) -> Va { return unsupported; }},
    MEDIA_METHOD(StreamFace, ReadData), MEDIA_METHOD(StreamFace, WriteData), MEDIA_METHOD(StreamFace, SetInfo)};
constexpr Method file_methods[] = {
    MEDIA_METHOD(FileFace, Info), MEDIA_METHOD(FileFace, GetStream), MEDIA_METHOD(FileFace, CreateStream),
    MEDIA_METHOD(FileFace, WriteData), MEDIA_METHOD(FileFace, ReadData), MEDIA_METHOD(FileFace, EndRecord),
    {"DeleteStream", [](Object&, Context&) -> Va { return unsupported; }}};
constexpr Method persist_methods[] = {
    MEDIA_METHOD(PersistFace, GetClassID), MEDIA_METHOD(PersistFace, IsDirty), MEDIA_METHOD(PersistFace, Load),
    MEDIA_MISSING(Save), MEDIA_MISSING(SaveCompleted), MEDIA_METHOD(PersistFace, GetCurFile)};

struct StreamingFace { // nothing to prepare for reading ahead
    virtual ~StreamingFace() = default;
    Va Begin(Context&) { return s_ok; }
    Va End(Context&) { return s_ok; }
};
constexpr Method streaming_methods[] = {MEDIA_METHOD(StreamingFace, Begin), MEDIA_METHOD(StreamingFace, End)};

} // namespace

constinit const Interface avi_stream{"IAVIStream", avi_guid(0x20021), nullptr, stream_methods};
constinit const Interface avi_file{"IAVIFile", avi_guid(0x20020), nullptr, file_methods};
constinit const Interface avi_streaming{"IAVIStreaming", avi_guid(0x20022), nullptr, streaming_methods};
constinit const Interface persist_file{"IPersistFile", guid(0x10b, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}), nullptr, persist_methods};

namespace {

// ---- Calls to streams of any origin ------------------------------------

StreamInfoW stream_info(Context& x, Va stream) {
    Scratch memory(x, sizeof(StreamInfoW));
    x.invoke(stream, 4, memory, sizeof(StreamInfoW));
    return x.memory.read<StreamInfoW>(memory);
}
Long find_sample(Context& x, Va stream, Long position, Dword flags) { return Long(x.invoke(stream, 5, position, flags)); }
std::vector<Byte> stream_format(Context& x, Va stream, Long position) {
    Scratch size(x, 8);
    if (failed(Dword(x.invoke(stream, 6, position, 0, size)))) return {};
    const auto n = x.memory.read<Dword>(size);
    if (!n || n > 1 << 20) return {};
    Scratch memory(x, n);
    if (failed(Dword(x.invoke(stream, 6, position, memory, size)))) return {};
    return read_array<Byte>(x.memory, memory, n);
}
Dword set_stream_format(Context& x, Va stream, Long position, std::span<const Byte> format) {
    Scratch memory(x, format.size());
    x.memory.write(memory, format.data(), format.size());
    return Dword(x.invoke(stream, 7, position, memory, format.size()));
}
Dword read_stream(Context& x, Va stream, Long start, Long samples, std::vector<Byte>& data, Long& count) {
    Scratch cells(x, 16);
    auto hr = Dword(x.invoke(stream, 8, start, samples, 0, 0, cells, cells + 8));
    if (failed(hr)) return hr;
    const auto n = x.memory.read<Dword>(cells);
    count = x.memory.read<Long>(cells + 8);
    data.clear();
    if (!n || n > 1 << 30) return n ? no_data : s_ok;
    Scratch memory(x, n);
    hr = Dword(x.invoke(stream, 8, start, samples, memory, n, cells, cells + 8));
    if (failed(hr)) return hr;
    count = x.memory.read<Long>(cells + 8);
    data = read_array<Byte>(x.memory, memory, std::min(n, x.memory.read<Dword>(cells)));
    return s_ok;
}
Dword write_stream(Context& x, Va stream, Long start, Long samples, std::span<const Byte> data, Dword flags) {
    Scratch memory(x, data.size() + 16);
    x.memory.write(memory + 16, data.data(), data.size());
    return Dword(x.invoke(stream, 9, start, samples, memory + 16, data.size(), flags, memory, memory + 8));
}

constexpr Dword find_next = 1, find_previous = 4, find_from_start = 8, find_key = 0x10, find_format = 0x40;

// Milliseconds and samples, as AVIStreamSampleToTime counts them.
Long sample_to_time(const StreamInfo& i, Long sample) {
    if (!i.rate) return -1;
    return Long(std::int64_t(sample) * i.scale * 1000 / i.rate + (std::int64_t(sample) * i.scale * 1000 % i.rate * 2 >= i.rate));
}
Long time_to_sample(const StreamInfo& i, Long time) {
    if (!i.scale) return -1;
    const auto d = std::int64_t(i.scale) * 1000, n = std::int64_t(time) * i.rate;
    return Long(n / d + (n % d * 2 >= d));
}

// ---- AVI files ---------------------------------------------------------

struct AviStreamObject;

struct Container : Object {
    GuestFile file;
    bool writable{}, dirty{};
    Dword mode{};

    avi::ReadAt reader(Context& x) { return [this, &x](std::uint64_t at, std::span<Byte> out) { return file.read_at(x, at, out); }; }
    avi::WriteAt writer(Context& x) { return [this, &x](std::uint64_t at, std::span<const Byte> in) { return file.write_at(x, at, in); }; }

    // OF_ or STGM_ mode bits, which agree as far as they matter here.
    Dword open_file(Context& x, const std::u16string& path, Dword flags) {
        const auto access = flags & 3, share = flags >> 4 & 7;
        writable = access != 0;
        mode = flags;
        const bool create = flags & 0x1000;
        const Dword sharing = share == 1 ? 0 : share == 2 ? 1 : share == 3 ? 2 : share == 4 ? 3 : writable || create ? 0 : 3;
        if (!file.open(x, path, writable || create ? GuestFile::read | GuestFile::write : GuestFile::read, sharing,
                       create ? GuestFile::create_always : GuestFile::open_existing)) return file_open;
        return s_ok;
    }
};

struct AviFile final : Container, FileFace, PersistFace {
    avi::File contents;
    avi::Writer output;
    std::vector<AviStreamObject*> objects; // the live object of each stream
    Dword edits{};

    std::vector<const Interface*> interfaces() const override { return {&avi_file, &persist_file}; }
    bool counts_inner() const override { return true; }
    Guid class_id() const override { return class_avi; }

    Dword load(Context& x, const std::u16string& name, Dword flags) override {
        if (file) return bad_param;
        if (const auto hr = open_file(x, name, flags)) return hr;
        path = name;
        if (flags & 0x1000) {
            contents.header.flags = 0x10; // AVIF_HASINDEX
            dirty = writable;
            return s_ok;
        }
        const auto size = file.size(x);
        if (writable && !size) { // an empty file is as good as a new one
            contents.header.flags = 0x10;
            dirty = true;
            return s_ok;
        }
        if (!contents.read(reader(x), size)) {
            file.close(x);
            return size < 12 ? file_read : bad_format;
        }
        writable = false; // finished files are not extended
        objects.resize(contents.streams.size());
        return s_ok;
    }

    FileInfoW info() {
        FileInfoW i{};
        const auto& h = contents.header;
        i.max_rate = h.max_rate;
        i.flags = h.flags;
        i.caps = 1 | (writable ? 2 : 0) | 4 | 8; // CANREAD, CANWRITE, ALLKEYFRAMES, NOCOMPRESSION
        i.streams = Dword(contents.streams.size());
        i.buffer_size = h.buffer_size;
        i.width = h.width;
        i.height = h.height;
        i.edits = edits;
        for (const auto& s : contents.streams) {
            if (!i.scale) { i.scale = s.header.scale; i.rate = s.header.rate; }
            if (i.rate && s.header.rate) {
                const double seconds = double(s.header.length + s.header.start) * s.header.scale / s.header.rate;
                i.length = std::max(i.length, i.scale ? Dword(std::lround(seconds * i.rate / i.scale)) : 0);
            }
        }
        std::ranges::copy(std::u16string_view(u"AVI Files"), i.type);
        return i;
    }
    Va Info(Context& x) override {
        if (!x.arg(1)) return bad_param;
        const auto i = info();
        x.memory.write(x.arg(1), &i, std::clamp<Long>(x.i32(2), 0, sizeof(i)));
        return std::size_t(std::max(0, x.i32(2))) < sizeof(i) ? small_buffer : s_ok;
    }
    Va GetStream(Context& x) override;
    Va CreateStream(Context& x) override;
    Va WriteData(Context& x) override {
        if (!writable) return read_only;
        if (!x.arg(2) || x.i32(3) < 0) return bad_param;
        contents.data[x.u32(1)] = read_array<Byte>(x.memory, x.arg(2), x.u32(3));
        dirty = true;
        return s_ok;
    }
    Va ReadData(Context& x) override {
        const auto it = contents.data.find(x.u32(1));
        return it == contents.data.end() ? no_data : put_sized(x, x.arg(2), x.arg(3), it->second);
    }

    void closing(Context& x) override {
        if (dirty && file) {
            auto& h = contents.header;
            h.frames = 0;
            h.max_rate = 0;
            h.buffer_size = 0;
            for (auto& s : contents.streams) {
                auto& sh = s.header;
                h.buffer_size = std::max(h.buffer_size, sh.buffer_size);
                std::uint64_t bytes = 0;
                for (const auto& c : s.chunks) bytes += c.size;
                if (const double seconds = sh.rate ? double(sh.length) * sh.scale / sh.rate : 0; seconds > 0)
                    h.max_rate += Dword(std::min(double(bytes) / seconds, 4e9));
                if (sh.type != avi::type_video) continue;
                h.frames = std::max(h.frames, sh.length);
                if (!h.frame_time && sh.rate) h.frame_time = Dword(1e6 * sh.scale / sh.rate);
                if (!h.width) { h.width = Dword(sh.frame[2] - sh.frame[0]); h.height = Dword(sh.frame[3] - sh.frame[1]); }
            }
            output.finish(writer(x), contents);
        }
        file.close(x);
    }
};

struct AviStreamObject final : Object, StreamFace {
    std::shared_ptr<AviFile> file; // which this holds one reference of
    std::size_t number;
    AviStreamObject(std::shared_ptr<AviFile> f, std::size_t n) : file(std::move(f)), number(n) {}

    avi::Stream& stream() const { return file->contents.streams[number]; }
    std::vector<const Interface*> interfaces() const override { return {&avi_stream}; }

    StreamInfoW info(Context&) override {
        const auto& s = stream();
        const auto& h = s.header;
        StreamInfoW i{};
        i.type = h.type; i.handler = h.handler; i.flags = h.flags;
        i.caps = 1 | (file->writable ? 2 : 0); // AVIFILECAPS_CANREAD, CANWRITE
        i.priority = h.priority; i.language = h.language;
        i.scale = h.scale; i.rate = h.rate; i.start = h.start;
        i.length = s.chunks.empty() ? h.length : Dword(s.samples());
        i.initial_frames = h.initial_frames;
        for (const auto& c : s.chunks) i.buffer_size = std::max(i.buffer_size, c.size);
        i.quality = h.quality; i.sample_size = h.sample_size;
        for (unsigned n = 0; n < 4; ++n) i.frame[n] = h.frame[n];
        if (h.type == avi::type_video && i.frame == std::array<Long, 4>{})
            i.frame = {0, 0, Long(file->contents.header.width), Long(file->contents.header.height)};
        const auto name = Text::decode_bytes(ansi_page, s.name);
        std::copy_n(name.begin(), std::min<std::size_t>(name.size(), 63), i.name);
        return i;
    }
    Dword format(Context&, Long, std::vector<Byte>& out) override {
        out = stream().format;
        return out.empty() ? no_data : s_ok;
    }
    Dword set_format(Context&, Long, std::span<const Byte> f) override {
        if (!file->writable) return read_only;
        auto& s = stream();
        if (!s.format.empty() && !s.chunks.empty()) return unsupported; // a palette change
        s.format.assign(f.begin(), f.end());
        if (s.header.type == avi::type_video && f.size() >= 40) {
            BitmapHeader h;
            std::memcpy(&h, f.data(), sizeof(h));
            if (s.header.frame == std::array<std::int16_t, 4>{}) s.header.frame = {0, 0, std::int16_t(h.width), std::int16_t(rows(h))};
        } else if (s.header.type == avi::type_audio && f.size() >= 14 && s.header.sample_size) {
            s.header.sample_size = std::max(1, f[12] | f[13] << 8);
        }
        return s_ok;
    }

    Dword read(Context& x, Long start, Long samples, Va buffer, Long size, Long& bytes, Long& count) override {
        auto& s = stream();
        const auto at = std::int64_t(start) - Long(s.header.start);
        const auto total = std::int64_t(s.samples());
        if (at < 0) return bad_param;
        if (at >= total || !samples) return s_ok;
        const auto unit = s.header.sample_size;
        const auto first = s.chunk_of(std::uint64_t(at));
        if (!unit) {
            const auto& c = s.chunks[first];
            bytes = Long(c.size);
            count = 1;
            if (!buffer) return s_ok;
            if (size < bytes) { count = 0; return small_buffer; }
            const auto data = file->file.bytes(x, c.offset, c.size);
            if (data.size() != c.size) return file_read;
            x.memory.write(buffer, data.data(), data.size());
            return s_ok;
        }
        auto want = std::min<std::int64_t>(samples < 0 ? INT64_MAX : samples, total - at);
        const auto rest = std::int64_t(s.starts[first] + s.chunks[first].size / unit) - at;
        if (samples < 0) want = rest; // AVISTREAMREAD_CONVENIENT
        if (buffer) want = std::min<std::int64_t>(want, size / Long(unit));
        if (buffer && !want) return small_buffer;
        want = std::min<std::int64_t>(want, 0x7fffffff / unit);
        count = Long(want);
        bytes = Long(want * unit);
        if (!buffer) return s_ok;
        auto position = std::uint64_t(at);
        for (auto left = want; left;) {
            const auto n = s.chunk_of(position);
            const auto& c = s.chunks[n];
            const auto skip = position - s.starts[n];
            const auto here = std::min<std::int64_t>(left, std::int64_t(c.size / unit - skip));
            if (here <= 0) return file_read;
            const auto data = file->file.bytes(x, c.offset + skip * unit, std::size_t(here) * unit);
            if (data.size() != std::size_t(here) * unit) return file_read;
            x.memory.write(buffer, data.data(), data.size());
            buffer += data.size();
            position += std::uint64_t(here);
            left -= here;
        }
        return s_ok;
    }
    Dword write(Context& x, Long start, Long samples, std::span<const Byte> data, Dword flags, Long& count) override {
        if (!file->writable) return read_only;
        auto& s = stream();
        if (s.format.empty()) return bad_format;
        const auto end = std::int64_t(s.samples()) + s.header.start;
        if (s.header.sample_size) {
            if (data.size() % s.header.sample_size) return bad_size;
        } else {
            if (samples != 1) return bad_param;
            // Frames that were left out repeat the last one.
            for (auto n = end; n < start; ++n)
                if (!file->output.add(file->writer(x), unsigned(number), s, {}, false)) return file_write;
        }
        if (start != -1 && start < end) return unsupported; // written data is not replaced
        const bool key = flags & 0x10 || s.header.type != avi::type_video; // AVIIF_KEYFRAME
        if (!file->output.add(file->writer(x), unsigned(number), s, data, key)) return file_write;
        s.header.length = Dword(s.samples());
        s.header.buffer_size = std::max(s.header.buffer_size, Dword(data.size()));
        file->dirty = true;
        ++file->edits;
        count = samples;
        return s_ok;
    }
    Long find(Context&, Long position, Dword flags) override {
        const auto& s = stream();
        const auto start = Long(s.header.start), end = Long(start + s.samples());
        if (flags & find_from_start) position = start;
        const bool forward = flags & (find_next | find_from_start);
        if (flags & find_format) {
            if (forward && position > start) return -1;
            position = start;
        } else if (s.header.sample_size) {
            if (position < start || position >= end) return -1;
        } else {
            if (!forward && position >= end) position = end - 1;
            while (position >= start && position < end && flags & find_key && !s.chunks[std::size_t(position - start)].key)
                position += forward ? 1 : -1;
            if (position < start || position >= end) return -1;
        }
        const auto return_type = flags & 0xf000;
        if (!return_type || s.chunks.empty()) return position;
        const auto n = s.chunk_of(std::uint64_t(position - start));
        const auto& c = s.chunks[n];
        switch (return_type) {
        case 0x1000: return s.header.sample_size ? Long(s.starts[n] + c.size / s.header.sample_size) - (position - start) : 1; // FIND_LENGTH
        case 0x2000: return Long(c.offset + (s.header.sample_size ? (position - start - s.starts[n]) * s.header.sample_size : 0)); // FIND_OFFSET
        case 0x3000: return Long(c.size);
        case 0x4000: return Long(n);
        }
        return -1;
    }
    Dword data(Context&, Dword id, std::vector<Byte>& out) override {
        if (id != fourcc('s', 't', 'r', 'd') || stream().extra.empty()) return no_data;
        out = stream().extra;
        return s_ok;
    }
    Dword set_data(Context&, Dword id, std::span<const Byte> d) override {
        if (!file->writable) return read_only;
        if (id != fourcc('s', 't', 'r', 'd')) return unsupported;
        stream().extra.assign(d.begin(), d.end());
        return s_ok;
    }
    void closing(Context& x) override {
        file->objects[number] = nullptr;
        x.core.release(x, *file);
    }
};

std::shared_ptr<AviStreamObject> new_stream(Context& x, AviFile& file, std::size_t number) {
    auto s = x.core.make<AviStreamObject>(std::static_pointer_cast<AviFile>(file.shared_from_this()), number);
    file.add_ref();
    file.objects[number] = s.get();
    return s;
}

Va AviFile::GetStream(Context& x) {
    if (!x.arg(1)) return bad_param;
    x.put<Va>(1, 0);
    const auto type = x.u32(2);
    auto skip = x.i32(3);
    for (std::size_t n = 0; n < contents.streams.size(); ++n) {
        if (type && contents.streams[n].header.type != type) continue;
        if (skip--) continue;
        if (objects[n]) {
            objects[n]->add_ref();
            x.put(1, objects[n]->pointer(avi_stream));
            return s_ok;
        }
        return x.give(x.arg(1), new_stream(x, *this, n), avi_stream);
    }
    return no_data;
}
Va AviFile::CreateStream(Context& x) {
    if (!x.arg(1) || !x.arg(2)) return bad_param;
    x.put<Va>(1, 0);
    if (!writable) return read_only;
    const auto i = x.memory.read<StreamInfoW>(x.arg(2));
    if (!i.type || !i.scale || !i.rate || contents.streams.size() >= 99) return bad_param;
    avi::Stream s;
    auto& h = s.header;
    h.type = i.type; h.handler = i.handler; h.flags = i.flags;
    h.priority = i.priority; h.language = i.language;
    h.initial_frames = i.initial_frames; h.scale = i.scale; h.rate = i.rate; h.start = i.start;
    h.quality = i.quality; h.sample_size = i.sample_size;
    for (unsigned n = 0; n < 4; ++n) h.frame[n] = std::int16_t(i.frame[n]);
    s.name = Text::encode_bytes(ansi_page, std::u16string_view(i.name, std::find(i.name, i.name + 63, u'\0')));
    contents.streams.push_back(std::move(s));
    objects.push_back(nullptr);
    dirty = true;
    return x.give(x.arg(1), new_stream(x, *this, contents.streams.size() - 1), avi_stream);
}

// ---- WAVE files --------------------------------------------------------

struct WaveFile final : Container, FileFace, PersistFace, StreamFace, StreamingFace {
    avi::Stream stream;
    std::uint64_t written{};
    bool created{};

    std::vector<const Interface*> interfaces() const override { return {&avi_file, &persist_file, &avi_stream}; }
    bool counts_inner() const override { return true; }
    Guid class_id() const override { return class_wave; }

    Dword load(Context& x, const std::u16string& name, Dword flags) override {
        if (file) return bad_param;
        if (const auto hr = open_file(x, name, flags)) return hr;
        path = name;
        if (flags & 0x1000 || (writable && !file.size(x))) return s_ok;
        if (!avi::read_wave(reader(x), file.size(x), stream)) {
            file.close(x);
            return bad_format;
        }
        created = true;
        writable = false;
        return s_ok;
    }
    Va Info(Context& x) override {
        if (!x.arg(1)) return bad_param;
        FileInfoW i{};
        i.max_rate = stream.header.rate;
        i.flags = 0x10;
        i.caps = 1 | (writable ? 2 : 0) | 4 | 8;
        i.streams = created;
        i.scale = stream.header.scale;
        i.rate = stream.header.rate;
        i.length = stream.header.length;
        std::ranges::copy(std::u16string_view(u"Sound Files"), i.type);
        x.memory.write(x.arg(1), &i, std::clamp<Long>(x.i32(2), 0, sizeof(i)));
        return std::size_t(std::max(0, x.i32(2))) < sizeof(i) ? small_buffer : s_ok;
    }
    Va GetStream(Context& x) override {
        if (!x.arg(1)) return bad_param;
        x.put<Va>(1, 0);
        if (!created || x.i32(3) || (x.u32(2) && x.u32(2) != avi::type_audio)) return no_data;
        add_ref();
        x.put(1, pointer(avi_stream));
        return s_ok;
    }
    Va CreateStream(Context& x) override {
        if (!x.arg(1) || !x.arg(2)) return bad_param;
        x.put<Va>(1, 0);
        if (!writable) return read_only;
        const auto i = x.memory.read<StreamInfoW>(x.arg(2));
        if (created || i.type != avi::type_audio) return unsupported;
        auto& h = stream.header;
        h.type = i.type; h.scale = i.scale; h.rate = i.rate; h.quality = i.quality; h.sample_size = i.sample_size;
        created = true;
        add_ref();
        x.put(1, pointer(avi_stream));
        return s_ok;
    }

    StreamInfoW info(Context&) override {
        const auto& h = stream.header;
        StreamInfoW i{};
        i.type = avi::type_audio; i.caps = 1 | (writable ? 2 : 0); i.scale = h.scale; i.rate = h.rate; i.length = h.length;
        i.buffer_size = h.buffer_size; i.quality = 0xffffffff; i.sample_size = h.sample_size;
        return i;
    }
    Dword format(Context&, Long, std::vector<Byte>& out) override {
        out = stream.format;
        return out.empty() ? no_data : s_ok;
    }
    Dword set_format(Context&, Long, std::span<const Byte> f) override {
        if (!writable) return read_only;
        if (written || f.size() < 16) return unsupported;
        stream.format.assign(f.begin(), f.end());
        stream.header.sample_size = std::max(1, f[12] | f[13] << 8);
        return s_ok;
    }
    Dword read(Context& x, Long start, Long samples, Va buffer, Long size, Long& bytes, Long& count) override {
        if (start < 0) return bad_param;
        const auto unit = std::max<Dword>(1, stream.header.sample_size);
        const auto left = std::int64_t(stream.header.length) - start;
        if (left <= 0 || !samples || stream.chunks.empty()) return s_ok;
        auto want = samples < 0 ? std::min<std::int64_t>(left, std::max<Dword>(1, 65536 / unit)) : std::min<std::int64_t>(left, samples);
        if (buffer) want = std::min<std::int64_t>(want, size / Long(unit));
        if (!want) return small_buffer;
        count = Long(want);
        bytes = Long(want * unit);
        if (!buffer) return s_ok;
        const auto data = file.bytes(x, stream.chunks[0].offset + std::uint64_t(start) * unit, std::size_t(bytes));
        if (data.size() != std::size_t(bytes)) return file_read;
        x.memory.write(buffer, data.data(), data.size());
        return s_ok;
    }
    Dword write(Context& x, Long start, Long samples, std::span<const Byte> data, Dword, Long& count) override {
        if (!writable) return read_only;
        if (stream.format.empty()) return bad_format;
        const auto unit = std::max<Dword>(1, stream.header.sample_size);
        if (data.size() % unit) return bad_size;
        const auto at = start < 0 ? written : std::uint64_t(start) * unit;
        const auto base = avi::wave_data(stream);
        if (!file.write_at(x, base + at, data)) return file_write;
        written = std::max(written, at + data.size());
        dirty = true;
        stream.header.length = Dword(written / unit);
        stream.header.buffer_size = std::max(stream.header.buffer_size, Dword(data.size()));
        stream.chunks.assign(1, {base, Dword(written), true});
        stream.starts.assign(1, 0);
        count = samples;
        return s_ok;
    }
    Long find(Context&, Long position, Dword flags) override {
        if (flags & find_from_start) position = 0;
        if (flags & find_format) return position && flags & find_next ? -1 : 0;
        return position < 0 || position >= Long(stream.header.length) ? -1 : position;
    }
    void closing(Context& x) override {
        if (dirty && file) avi::write_wave(writer(x), stream, written);
        file.close(x);
    }
};

// ---- Streams made of parts of others -----------------------------------

struct EditFace {
    virtual ~EditFace() = default;
    virtual Va Cut(Context&) = 0;
    virtual Va Copy(Context&) = 0;
    virtual Va Paste(Context&) = 0;
    virtual Va Clone(Context&) = 0;
    virtual Va SetInfo(Context&) = 0;
};
constexpr Method edit_methods[] = {MEDIA_METHOD(EditFace, Cut), MEDIA_METHOD(EditFace, Copy), MEDIA_METHOD(EditFace, Paste),
                                   MEDIA_METHOD(EditFace, Clone), MEDIA_METHOD(EditFace, SetInfo)};

} // namespace
constinit const Interface avi_edit_stream{"IAVIEditStream", avi_guid(0x20024), nullptr, edit_methods};
namespace {

struct EditStream final : Object, StreamFace, EditFace {
    struct Segment { std::shared_ptr<Ptr> stream; Long start, length; };
    std::vector<Segment> segments;
    StreamInfoW details{};

    std::vector<const Interface*> interfaces() const override { return {&avi_stream, &avi_edit_stream}; }
    Long length() const {
        std::int64_t n = 0;
        for (const auto& s : segments) n += s.length;
        return Long(n);
    }
    StreamInfoW info(Context&) override {
        auto i = details;
        i.length = Dword(length());
        return i;
    }
    // The segment with a sample, and how far into it.
    std::optional<std::pair<std::size_t, Long>> at(Long position) const {
        position -= Long(details.start);
        if (position < 0) return {};
        for (std::size_t n = 0; n < segments.size(); ++n) {
            if (position < segments[n].length) return std::pair{n, position};
            position -= segments[n].length;
        }
        return {};
    }
    Dword format(Context& x, Long position, std::vector<Byte>& out) override {
        auto place = at(position);
        if (!place && !segments.empty()) place = std::pair{std::size_t(0), 0};
        if (!place) return no_data;
        const auto s = segments[place->first];
        out = stream_format(x, s.stream->get(), s.start + place->second);
        return out.empty() ? no_data : s_ok;
    }
    Dword read(Context& x, Long start, Long samples, Va buffer, Long size, Long& bytes, Long& count) override {
        const auto place = at(start);
        if (!place) return start < Long(details.start) ? bad_param : s_ok;
        const auto s = segments[place->first];
        const auto left = s.length - place->second;
        Scratch cells(x, 16);
        const auto hr = Dword(x.invoke(s.stream->get(), 8, s.start + place->second, samples < 0 ? samples : std::min(samples, left), buffer,
                                       size, cells, cells + 8));
        bytes = x.memory.read<Long>(cells);
        count = x.memory.read<Long>(cells + 8);
        return hr;
    }
    Long find(Context& x, Long position, Dword flags) override {
        const auto start = Long(details.start), end = start + length();
        if (flags & find_from_start) position = start;
        if (!(flags & (find_next | find_from_start)) && position >= end) position = end - 1;
        if (flags & find_format) return position >= start && !(flags & find_next && position > start) ? start : -1;
        while (const auto place = at(position)) {
            const auto s = segments[place->first];
            const auto inside = s.start + place->second;
            const auto found = flags & find_key ? find_sample(x, s.stream->get(), inside, (flags & ~0xf000u & ~find_from_start) | (flags & find_from_start ? find_next : 0)) : inside;
            if (found >= s.start && found < s.start + s.length)
                return flags & 0xf000 ? find_sample(x, s.stream->get(), found, flags & ~find_from_start) : position + found - inside;
            position = flags & (find_next | find_from_start) ? position + s.length - place->second : position - place->second - 1;
        }
        return -1;
    }
    Dword data(Context& x, Dword id, std::vector<Byte>& out) override {
        if (segments.empty()) return no_data;
        const auto stream = segments.front().stream;
        Scratch size(x, 8);
        if (const auto hr = Dword(x.invoke(stream->get(), 11, id, 0, size))) return hr;
        Scratch memory(x, x.memory.read<Dword>(size) + 1);
        if (const auto hr = Dword(x.invoke(stream->get(), 11, id, memory, size))) return hr;
        out = read_array<Byte>(x.memory, memory, x.memory.read<Dword>(size));
        return s_ok;
    }
    Dword set_info(Context&, const StreamInfoW& i) override {
        const auto keep = details;
        details = i;
        details.type = keep.type;
        details.handler = keep.handler;
        details.caps = keep.caps;
        details.length = keep.length;
        details.edits = keep.edits + 1;
        return s_ok;
    }
    Va SetInfo(Context& x) override { return StreamFace::SetInfo(x); }

    std::shared_ptr<EditStream> part(Context& x, Long start, Long count) {
        auto copy = x.core.make<EditStream>();
        copy->details = details;
        copy->details.start = 0;
        for (const auto& s : segments) {
            const auto from = std::max(start, 0), to = std::min(start + count, s.length);
            if (from < to) copy->segments.push_back({s.stream, s.start + from, to - from});
            start -= s.length;
        }
        return copy;
    }
    // The stretch that the cells of a call name, limited to the stream.
    bool range(Context& x, Long& start, Long& count) {
        if (!x.arg(1) || !x.arg(2)) return false;
        start = x.memory.read<Long>(x.arg(1)) - Long(details.start);
        count = x.memory.read<Long>(x.arg(2));
        if (start < 0 || count < 0) return false;
        count = std::min(count, std::max(0, length() - start));
        x.memory.write(x.arg(1), start + Long(details.start));
        x.memory.write(x.arg(2), count);
        return true;
    }
    Va Copy(Context& x) override {
        Long start, count;
        if (!x.arg(3) || !range(x, start, count)) return bad_param;
        return x.give(x.arg(3), part(x, start, count), avi_stream);
    }
    Va Cut(Context& x) override {
        Long start, count;
        if (!range(x, start, count)) return bad_param;
        if (x.arg(3)) x.give(x.arg(3), part(x, start, count), avi_stream);
        split(start);
        split(start + count);
        Long at = 0;
        std::vector<Segment> kept;
        for (auto& s : segments) {
            const auto length = s.length;
            if (at < start || at >= start + count) kept.push_back(std::move(s));
            at += length;
        }
        segments = std::move(kept);
        ++details.edits;
        return s_ok;
    }
    void split(Long position) {
        for (std::size_t n = 0; n < segments.size(); ++n) {
            auto& s = segments[n];
            if (position > 0 && position < s.length) {
                const Segment tail{s.stream, s.start + position, s.length - position};
                s.length = position;
                segments.insert(segments.begin() + long(n) + 1, tail);
                return;
            }
            position -= s.length;
        }
    }
    Va Paste(Context& x) override {
        const auto source = x.arg(3);
        if (!x.arg(1) || !x.arg(2) || !source) return bad_param;
        const auto given = stream_info(x, source);
        if (details.type && given.type != details.type) return unsupported;
        const auto from = x.i32(4);
        auto count = x.i32(5);
        const auto end = Long(given.start + given.length);
        if (from < Long(given.start) || from > end) return bad_param;
        count = count < 0 ? end - from : std::min(count, end - from);
        if (!segments.empty() && count) {
            auto a = stream_format(x, segments.front().stream->get(), segments.front().start), b = stream_format(x, source, from);
            // The size of a picture is not part of its format.
            if (given.type == avi::type_video && a.size() >= 24 && b.size() >= 24) std::fill_n(a.begin() + 20, 4, 0), std::fill_n(b.begin() + 20, 4, 0);
            if (a != b) return unsupported;
        }
        auto position = std::clamp(x.memory.read<Long>(x.arg(1)) - Long(details.start), 0, length());
        std::vector<Segment> added;
        if (const auto ours = x.core.as<EditStream>(source)) {
            const auto copy = ours->part(x, from - Long(given.start), count);
            added = copy->segments;
            x.core.release(x, *copy);
        } else if (count) {
            added.push_back({std::make_shared<Ptr>(Ptr::add(x, source)), from, count});
        }
        if (!details.type) {
            const auto edits = details.edits;
            details = given;
            details.start = 0;
            details.edits = edits;
        }
        split(position);
        x.memory.write(x.arg(1), position + Long(details.start));
        x.memory.write(x.arg(2), count);
        std::size_t n = 0;
        for (; n < segments.size() && position > 0; ++n) position -= segments[n].length;
        segments.insert(segments.begin() + long(n), added.begin(), added.end());
        ++details.edits;
        return s_ok;
    }
    Va Clone(Context& x) override {
        if (!x.arg(1)) return bad_param;
        auto copy = part(x, 0, length());
        copy->details = details;
        return x.give(x.arg(1), copy, avi_stream);
    }
};

// ---- Decompressed frames -----------------------------------------------

struct FrameFace {
    virtual ~FrameFace() = default;
    virtual Va GetFrame(Context&) = 0;
    virtual Va Begin(Context&) = 0;
    virtual Va End(Context&) = 0;
    virtual Va SetFormat(Context&) = 0;
};
constexpr Method frame_methods[] = {MEDIA_METHOD(FrameFace, GetFrame), MEDIA_METHOD(FrameFace, Begin), MEDIA_METHOD(FrameFace, End),
                                    MEDIA_METHOD(FrameFace, SetFormat)};

} // namespace
constinit const Interface get_frame{"IGetFrame", avi_guid(0x20023), nullptr, frame_methods};
namespace {

struct Frames final : Object, FrameFace {
    Ptr stream;
    Va ic{};
    Long last{-1};
    std::vector<Byte> input;           // the format
    std::unique_ptr<Scratch> output;   // header and bits
    std::size_t header{};

    std::vector<const Interface*> interfaces() const override { return {&get_frame}; }
    void close(Context& x) {
        if (const auto old = std::exchange(ic, 0)) {
            vfw::send(x, old, vfw::icm_decompress_end);
            vfw::close(x, old);
        }
        last = -1;
    }
    void closing(Context& x) override { close(x); stream.reset(); }

    Dword set(Context& x, Va wanted) {
        close(x);
        const auto info = stream_info(x, stream.get());
        input = stream_format(x, stream.get(), Long(info.start));
        if (info.type != avi::type_video || input.size() < 40) return bad_format;
        Scratch in(x, input.size() + 1024);
        x.memory.write(in, input.data(), input.size());
        const auto source = Dib::read(x.memory, in);
        Dib target;
        const bool best = wanted == 1; // AVIGETFRAMEF_BESTDISPLAYFMT
        if (wanted && !best) {
            target = Dib::read(x.memory, wanted);
        } else if (source.plain() && !best) {
            target = source;
            target.h.size = 40;
        } else {
            target.h.width = source.h.width;
            target.h.height = Long(rows(source.h));
            target.h.bits = best ? 32 : 24;
        }
        if (target.h.width <= 0) target.h.width = source.h.width;
        if (!target.h.height) target.h.height = Long(rows(source.h));
        target.h.image_size = Dword(image_bytes(target.h));
        if (!target.plain()) return bad_format;
        header = target.header_bytes();
        output = std::make_unique<Scratch>(x, header + target.h.image_size);
        x.memory.write(*output, target.h);
        if (target.h.bits <= 8) x.memory.write(*output + target.h.size, target.colors.data(), 4 * target.colors.size());
        else if (header > target.h.size) x.memory.write(*output + target.h.size, target.masks);
        if (source.plain()) return s_ok; // converted here
        ic = vfw::locate(x, vfw::type_video, info.handler, in, *output, vfw::mode_decompress);
        if (!ic && !wanted) { // what the driver makes best
            ic = vfw::locate(x, vfw::type_video, info.handler, in, 0, vfw::mode_decompress);
            if (const auto format = ic ? vfw::decompressed_format(x, ic, in) : std::vector<Byte>{}; !format.empty()) {
                BitmapHeader h;
                std::memcpy(&h, format.data(), sizeof(h));
                header = format.size();
                output = std::make_unique<Scratch>(x, header + image_bytes(h));
                x.memory.write(*output, format.data(), header);
            }
        }
        if (!ic) return no_compressor;
        if (vfw::send(x, ic, vfw::icm_decompress_begin, in, *output)) {
            close(x);
            return compressor;
        }
        return s_ok;
    }
    Va frame(Context& x, Long position) {
        if (!output) return 0;
        if (position == last) return *output;
        const auto info = stream_info(x, stream.get());
        if (position < Long(info.start) || position >= Long(info.start + info.length)) return 0;
        Long first = position;
        if (ic) {
            first = find_sample(x, stream.get(), position, find_previous | find_key);
            if (first < 0) first = Long(info.start);
            if (last >= first && last < position) first = last + 1;
        }
        std::vector<Byte> data;
        for (auto n = first; n <= position; ++n) {
            Long count = 0;
            if (failed(read_stream(x, stream.get(), n, 1, data, count))) return 0;
            if (data.empty()) continue; // the frame before stays
            Scratch in(x, input.size() + 1024 + data.size());
            auto format = input;
            const auto size = Dword(data.size());
            std::memcpy(format.data() + offsetof(BitmapHeader, image_size), &size, 4);
            x.memory.write(in, format.data(), format.size());
            const Va bits = in + input.size() + 1024;
            x.memory.write(bits, data.data(), data.size());
            if (ic) {
                const bool key = find_sample(x, stream.get(), n, find_previous | find_key) == n;
                const Dword flags = (key ? 0 : 0x08000000) | (n < position ? 0x20000000 : 0); // NOTKEYFRAME, PREROLL
                if (vfw::decompress(x, ic, flags, in, bits, *output, *output + header) < 0) return 0;
            } else {
                const auto source = Dib::read(x.memory, in), target = Dib::read(x.memory, *output);
                std::vector<Byte> out(image_bytes(target.h));
                Picture::load(source, data).store(target, out);
                x.memory.write(*output + header, out.data(), out.size());
            }
        }
        last = position;
        return *output;
    }
    Va GetFrame(Context& x) override { return frame(x, x.i32(1)); }
    Va Begin(Context&) override { return s_ok; }
    Va End(Context&) override { return s_ok; }
    Va SetFormat(Context& x) override {
        if (const auto hr = set(x, x.arg(1))) return hr;
        return x.arg(2) || x.i32(3) || x.i32(4) ? unsupported : s_ok; // pictures go to our memory, unscaled
    }
};

// ---- Compressed streams ------------------------------------------------

// Compresses what is written before it reaches `stream`, or what is read
// after it comes from there.
struct CompressStream final : Object, StreamFace {
    Ptr stream;
    Options options{};
    std::vector<Byte> wanted; // the audio format asked for
    std::vector<Byte> input, output;
    // video
    Va ic{};
    std::unique_ptr<Scratch> memory;
    std::size_t limit{};
    Long next{}, since_key{};
    std::shared_ptr<Frames> frames;
    // audio
    std::unique_ptr<AudioStream> audio;
    Wave from, to;
    std::vector<Byte> rest;

    std::vector<const Interface*> interfaces() const override { return {&avi_stream}; }
    void closing(Context& x) override {
        if (audio && !rest.empty()) {
            // The last block is filled with silence.
            rest.resize(rest.size() + std::size_t(from.average), from.bits == 8 ? 0x80 : 0);
            std::vector<Byte> out;
            audio->convert(rest, to.align, out);
            if (!out.empty()) write_stream(x, stream.get(), -1, Long(out.size() / to.align), out, 0x10);
        }
        if (ic) {
            vfw::send(x, ic, vfw::icm_compress_end);
            vfw::close(x, ic);
        }
        if (frames) x.core.release(x, *frames);
        stream.reset();
    }
    StreamInfoW info(Context& x) override {
        auto i = stream_info(x, stream.get());
        if (i.type == avi::type_video && options.handler) i.handler = options.handler;
        return i;
    }

    Va in() const { return *memory; }
    Va out() const { return *memory + 2048; }
    Va before() const { return *memory + 4096; }
    Va bits() const { return before() + image_bytes(header()); }
    Va packed() const { return bits() + image_bytes(header()); }
    BitmapHeader header() const { BitmapHeader h; std::memcpy(&h, input.data(), sizeof(h)); return h; }

    Dword start_video(Context& x, std::span<const Byte> format) {
        if (format.size() < 40 || format.size() > 1064) return bad_format;
        input.assign(format.begin(), format.end());
        const auto h = header();
        if (h.compression != bi_rgb || !sane(h)) return bad_format;
        memory = std::make_unique<Scratch>(x, 4096 + 2 * image_bytes(h) + 16);
        x.memory.write(in(), input.data(), input.size());
        ic = vfw::locate(x, vfw::type_video, options.handler, in(), 0, vfw::mode_compress);
        if (!ic) return no_compressor;
        const auto size = vfw::send(x, ic, vfw::icm_compress_get_format, in());
        if (size < 40 || size > 2048 || vfw::send(x, ic, vfw::icm_compress_get_format, in(), out()) ||
            vfw::send(x, ic, vfw::icm_compress_begin, in(), out())) return compressor;
        output = read_array<Byte>(x.memory, out(), std::size_t(size));
        limit = Dword(vfw::send(x, ic, vfw::icm_compress_get_size, in(), out()));
        auto bigger = std::make_unique<Scratch>(x, 4096 + 2 * image_bytes(h) + limit + 16);
        x.memory.write(*bigger, input.data(), input.size());
        x.memory.write(*bigger + 2048, output.data(), output.size());
        memory = std::move(bigger);
        if (options.quality == 0xffffffff || !(options.flags & 8)) { // AVICOMPRESSF_VALID
            Scratch cell(x, 8);
            if (!vfw::send(x, ic, vfw::icm_get_default_quality, cell)) options.quality = x.memory.read<Dword>(cell);
        }
        return s_ok;
    }
    Dword compress(Context& x, std::span<const Byte> data, std::vector<Byte>& result, bool& key) {
        if (data.size() < image_bytes(header())) return bad_size;
        x.memory.write(bits(), data.data(), image_bytes(header()));
        const bool force = !next || (options.flags & 4 && options.key_every && since_key >= Long(options.key_every)); // KEYFRAMES
        Scratch cells(x, 16);
        vfw::Compression c;
        c.flags = force;
        c.out = out(); c.data = packed(); c.in = in(); c.bits = bits();
        c.chunk = cells; c.result = cells + 8;
        c.frame = next;
        c.quality = options.quality;
        if (!force) { c.previous = in(); c.previous_bits = before(); }
        if (vfw::compress(x, ic, c)) return compressor;
        result = read_array<Byte>(x.memory, packed(), x.memory.read<Dword>(out() + offsetof(BitmapHeader, image_size)));
        key = x.memory.read<Dword>(cells + 8) & 0x10;
        since_key = key ? 1 : since_key + 1;
        ++next;
        x.memory.write(before(), data.data(), image_bytes(header()));
        return s_ok;
    }

    Dword set_format(Context& x, Long position, std::span<const Byte> format) override {
        const auto i = stream_info(x, stream.get());
        if (i.type == avi::type_video) {
            if (ic) return unsupported;
            if (const auto hr = start_video(x, format)) return hr;
            return set_stream_format(x, stream.get(), position, output);
        }
        if (i.type != avi::type_audio || wanted.empty()) return set_stream_format(x, stream.get(), position, format);
        from = Wave::parse(format);
        to = Wave::parse(wanted);
        audio = open_audio(from, to);
        return audio ? set_stream_format(x, stream.get(), position, wanted) : no_compressor;
    }
    Dword format(Context& x, Long position, std::vector<Byte>& out_format) override {
        if (output.empty()) {
            out_format = stream_format(x, stream.get(), position);
            const auto i = stream_info(x, stream.get());
            if (i.type == avi::type_video && !out_format.empty()) {
                if (const auto hr = prepare_reading(x)) return hr;
                out_format = output;
            }
            return out_format.empty() ? no_data : s_ok;
        }
        out_format = output;
        return s_ok;
    }
    Dword prepare_reading(Context& x) {
        if (frames) return s_ok;
        frames = x.core.make<Frames>();
        frames->stream = Ptr::add(x, stream.get());
        if (const auto hr = frames->set(x, 0)) return hr;
        const auto dib = Dib::read(x.memory, *frames->output, false);
        return start_video(x, read_array<Byte>(x.memory, *frames->output, dib.header_bytes()));
    }
    Dword read(Context& x, Long start, Long samples, Va buffer, Long size, Long& bytes, Long& count) override {
        const auto i = stream_info(x, stream.get());
        if (i.type != avi::type_video) {
            Scratch cells(x, 16);
            const auto hr = Dword(x.invoke(stream.get(), 8, start, samples, buffer, size, cells, cells + 8));
            bytes = x.memory.read<Long>(cells);
            count = x.memory.read<Long>(cells + 8);
            return hr;
        }
        if (const auto hr = prepare_reading(x)) return hr;
        if (!buffer) { bytes = Long(limit); count = 1; return s_ok; }
        const auto frame = frames->frame(x, start);
        if (!frame) return no_data;
        if (start != next + Long(i.start)) next = 0; // out of order: a key frame
        std::vector<Byte> result;
        bool key = false;
        if (const auto hr = compress(x, read_array<Byte>(x.memory, frame + frames->header, image_bytes(header())), result, key)) return hr;
        next = start - Long(i.start) + 1;
        bytes = Long(result.size());
        if (size < bytes) return small_buffer;
        x.memory.write(buffer, result.data(), result.size());
        count = 1;
        return s_ok;
    }
    Dword write(Context& x, Long start, Long samples, std::span<const Byte> data, Dword flags, Long& count) override {
        count = samples;
        if (ic) {
            std::vector<Byte> result;
            bool key = false;
            if (const auto hr = compress(x, data, result, key)) return hr;
            return write_stream(x, stream.get(), start, 1, result, key ? 0x10 : 0);
        }
        if (audio) {
            rest.insert(rest.end(), data.begin(), data.end());
            std::vector<Byte> out;
            const auto used = audio->convert(rest, std::size_t(1) << 30, out);
            rest.erase(rest.begin(), rest.begin() + long(used));
            return out.empty() ? s_ok : write_stream(x, stream.get(), -1, Long(out.size() / to.align), out, 0x10);
        }
        return write_stream(x, stream.get(), start, samples, data, flags);
    }
    Long find(Context& x, Long position, Dword flags) override { return find_sample(x, stream.get(), position, flags); }
};

// ---- A file of given streams -------------------------------------------

struct StreamsFile final : Object, FileFace {
    std::vector<Ptr> streams;
    std::vector<const Interface*> interfaces() const override { return {&avi_file}; }
    void closing(Context&) override { streams.clear(); }
    Va Info(Context& x) override {
        FileInfoW i{};
        i.flags = 0x10;
        i.caps = 1 | 4 | 8;
        i.streams = Dword(streams.size());
        for (std::size_t n = 0; n < streams.size(); ++n) {
            const auto s = stream_info(x, streams[n].get());
            if (!i.scale) { i.scale = s.scale; i.rate = s.rate; }
            if (i.rate && s.rate && i.scale) i.length = std::max(i.length, Dword(double(s.length) * s.scale / s.rate * i.rate / i.scale + 0.5));
            i.width = std::max(i.width, Dword(s.frame[2] - s.frame[0]));
            i.height = std::max(i.height, Dword(s.frame[3] - s.frame[1]));
            i.buffer_size = std::max(i.buffer_size, s.buffer_size);
        }
        x.memory.write(x.arg(1), &i, std::clamp<Long>(x.i32(2), 0, sizeof(i)));
        return s_ok;
    }
    Va GetStream(Context& x) override {
        if (!x.arg(1)) return bad_param;
        x.put<Va>(1, 0);
        const auto type = x.u32(2);
        auto skip = x.i32(3);
        for (std::size_t n = 0; n < streams.size(); ++n) {
            if (type && stream_info(x, streams[n].get()).type != type) continue;
            if (skip--) continue;
            x.add_ref(streams[n].get());
            x.put(1, streams[n].get());
            return s_ok;
        }
        return no_data;
    }
};

// ---- Exports -----------------------------------------------------------

struct Module : State { Dword users{}; };

Va AVIFileInit(Context& x) {
    ++x.core.state<Module>().users;
    x.system("ole32.dll", "OleInitialize", 0);
    return 0;
}
Va AVIFileExit(Context& x) {
    auto& users = x.core.state<Module>().users;
    if (users) {
        --users;
        x.system("ole32.dll", "OleUninitialize");
    }
    return 0;
}

// The first bytes tell what a file is; for a new one, its name does.
bool is_wave(Context& x, const std::u16string& path, bool create) {
    if (!create) {
        GuestFile f;
        if (!f.open(x, path, GuestFile::read, 3, GuestFile::open_existing)) return false;
        const auto head = f.bytes(x, 0, 12);
        f.close(x);
        if (head.size() == 12) return !std::memcmp(head.data(), "RIFF", 4) && !std::memcmp(head.data() + 8, "WAVE", 4);
    }
    const auto dot = path.rfind(u'.');
    return dot != path.npos && fold_case(path.substr(dot)) == fold_case(u".wav");
}

template<class T> Dword open_as(Context& x, const std::u16string& path, Dword mode, Ptr& out) {
    const auto file = x.core.make<T>();
    out = Ptr::take(file->pointer(avi_file));
    const auto hr = file->load(x, path, mode);
    if (hr) out.reset();
    return hr;
}

} // namespace

Dword open_avi_file(Context& x, const std::u16string& path, Dword mode, Ptr& out) {
    if (mode & 0x1000) mode = (mode & ~3u) | 1; // OF_CREATE implies writing
    return is_wave(x, path, mode & 0x1000) ? open_as<WaveFile>(x, path, mode, out) : open_as<AviFile>(x, path, mode, out);
}

namespace {

template<bool Wide> Va file_open_call(Context& x) {
    if (!x.arg(0) || !x.arg(1)) return bad_param;
    x.put<Va>(0, 0);
    const auto path = x.text(x.arg(1), Wide);
    const auto mode = x.u32(2);
    Ptr file;
    if (x.arg(3) && x.id(3) != class_avi && x.id(3) != class_wave) { // a handler of the program
        Scratch memory(x, 32 + 2 * path.size() + 2);
        x.memory.write(memory + 8, avi_file.id);
        if (const auto hr = Dword(x.system("ole32.dll", "CoCreateInstance", x.arg(3), 0, 1, memory + 8, memory))) return hr;
        file = Ptr::take(x.memory.read<Va>(memory));
        const auto persist = x.query(file.get(), persist_file.id);
        if (!persist) return unsupported;
        x.memory.write(memory + 32, path.c_str(), 2 * path.size() + 2);
        if (const auto hr = Dword(x.invoke(persist.get(), 5, memory + 32, mode))) return hr;
    } else if (const auto hr = open_avi_file(x, path, mode, file)) {
        return hr;
    }
    x.put(0, file.detach());
    return s_ok;
}

template<unsigned Slot, unsigned Count> Va forward(Context& x) {
    if (!x.arg(0)) return bad_param;
    if constexpr (Count == 0) return x.invoke(x.arg(0), Slot);
    else if constexpr (Count == 2) return x.invoke(x.arg(0), Slot, x.arg(1), x.arg(2));
    else if constexpr (Count == 3) return x.invoke(x.arg(0), Slot, x.arg(1), x.arg(2), x.arg(3));
    else if constexpr (Count == 6) return x.invoke(x.arg(0), Slot, x.arg(1), x.arg(2), x.arg(3), x.arg(4), x.arg(5), x.arg(6));
    else return x.invoke(x.arg(0), Slot, x.arg(1), x.arg(2), x.arg(3), x.arg(4), x.arg(5), x.arg(6), x.arg(7));
}
// Releasing a stream that is gone is a mistake programs make.
Va release_call(Context& x) { return x.arg(0) ? x.invoke(x.arg(0), 2) : 0; }

// A structure that ends in a name, from and to its ANSI form.
template<class W> std::vector<Byte> to_ansi(const W& wide, std::size_t head, const char16_t (&name)[64]) {
    std::vector<Byte> out(head + 64);
    std::memcpy(out.data(), &wide, head);
    const auto text = Text::encode_bytes(ansi_page, std::u16string_view(name, std::find(name, name + 63, u'\0')));
    std::copy_n(text.begin(), std::min<std::size_t>(text.size(), 63), out.begin() + long(head));
    return out;
}
StreamInfoW from_ansi(Context& x, Va address) {
    StreamInfoW w{};
    static_cast<StreamInfo&>(w) = x.memory.read<StreamInfo>(address);
    auto text = read_array<char>(x.memory, address + sizeof(StreamInfo), 64);
    text.back() = 0;
    const auto name = Text::decode_bytes(ansi_page, text.data());
    std::copy_n(name.begin(), std::min<std::size_t>(name.size(), 63), w.name);
    return w;
}
Va AVIStreamInfoA(Context& x) {
    if (!x.arg(0)) return bad_param;
    if (x.i32(2) < Long(sizeof(StreamInfo) + 64)) return bad_size;
    const auto w = stream_info(x, x.arg(0));
    const auto a = to_ansi(w, sizeof(StreamInfo), w.name);
    x.memory.write(x.arg(1), a.data(), a.size());
    return s_ok;
}
Va AVIFileInfoA(Context& x) {
    if (!x.arg(0)) return bad_param;
    if (x.i32(2) < Long(sizeof(FileInfo) + 64)) return bad_size;
    Scratch memory(x, sizeof(FileInfoW));
    const auto hr = Dword(x.invoke(x.arg(0), 3, memory, sizeof(FileInfoW)));
    const auto w = x.memory.read<FileInfoW>(memory);
    const auto a = to_ansi(w, sizeof(FileInfo), w.type);
    x.memory.write(x.arg(1), a.data(), a.size());
    return hr;
}
Va AVIFileCreateStreamA(Context& x) {
    if (!x.arg(0) || !x.arg(2)) return bad_param;
    Scratch memory(x, sizeof(StreamInfoW));
    x.memory.write(memory, from_ansi(x, x.arg(2)));
    return x.invoke(x.arg(0), 5, x.arg(1), memory);
}

template<bool Wide> Va open_from_file(Context& x) {
    // (stream, file, type, number, mode, handler)
    if (!x.arg(0) || !x.arg(1)) return bad_param;
    x.put<Va>(0, 0);
    Ptr file;
    if (const auto hr = open_avi_file(x, x.text(x.arg(1), Wide), x.u32(4), file)) return hr;
    return x.invoke(file.get(), 4, x.arg(0), x.u32(2), x.i32(3));
}

Va AVIStreamStart(Context& x) { return x.arg(0) ? stream_info(x, x.arg(0)).start : Va(-1); }
Va AVIStreamLength(Context& x) { return x.arg(0) ? stream_info(x, x.arg(0)).length : Va(-1); }
Va AVIStreamSampleToTime(Context& x) {
    return x.arg(0) ? Va(Dword(sample_to_time(stream_info(x, x.arg(0)), x.i32(1)))) : Va(0xffffffff);
}
Va AVIStreamTimeToSample(Context& x) {
    if (!x.arg(0) || x.i32(1) < 0) return 0xffffffff;
    const auto i = stream_info(x, x.arg(0));
    const auto n = time_to_sample(i, x.i32(1));
    return Dword(n < 0 ? n : std::clamp(n, Long(i.start), std::max(Long(i.start), Long(i.start + i.length) - 1)));
}
Va AVIStreamFindSample(Context& x) { return x.arg(0) ? Dword(find_sample(x, x.arg(0), x.i32(1), x.u32(2))) : 0xffffffff; }

template<unsigned Slot> Va streaming(Context& x) {
    if (!x.arg(0)) return bad_param;
    const auto s = x.query(x.arg(0), avi_streaming.id);
    if (!s) return s_ok;
    return Slot == 3 ? x.invoke(s.get(), 3, x.arg(1), x.arg(2), x.arg(3)) : x.invoke(s.get(), 4);
}

Va AVIStreamGetFrameOpen(Context& x) {
    if (!x.arg(0)) return 0;
    const auto frames = x.core.make<Frames>();
    frames->stream = Ptr::add(x, x.arg(0));
    if (!failed(frames->set(x, x.arg(1)))) return frames->pointer(get_frame);
    x.core.release(x, *frames);
    return 0;
}
Va AVIStreamGetFrame(Context& x) { return x.arg(0) ? x.invoke(x.arg(0), 3, x.arg(1)) : 0; }
Va AVIStreamGetFrameClose(Context& x) {
    if (x.arg(0)) x.release(x.arg(0));
    return s_ok;
}

Va AVIStreamCreate(Context& x) {
    if (!x.arg(0) || !x.arg(3)) return bad_param;
    x.put<Va>(0, 0);
    Scratch memory(x, 32);
    x.memory.write(memory + 8, avi_stream.id);
    if (const auto hr = Dword(x.system("ole32.dll", "CoCreateInstance", x.arg(3), 0, 1, memory + 8, memory))) return hr;
    auto s = Ptr::take(x.memory.read<Va>(memory));
    if (const auto hr = Dword(x.invoke(s.get(), 3, x.arg(1), x.arg(2)))) return hr;
    x.put(0, s.detach());
    return s_ok;
}

Va CreateEditableStream(Context& x) {
    if (!x.arg(0)) return bad_param;
    x.put<Va>(0, 0);
    const auto source = x.arg(1);
    if (source)
        if (const auto edit = x.query(source, avi_edit_stream.id)) return x.invoke(edit.get(), 6, x.arg(0));
    auto s = x.core.make<EditStream>();
    if (source) {
        s->details = stream_info(x, source);
        s->segments.push_back({std::make_shared<Ptr>(Ptr::add(x, source)), Long(s->details.start), Long(s->details.length)});
        s->details.start = 0;
    }
    return x.give(x.arg(0), s, avi_stream);
}

template<unsigned Slot, unsigned Count> Va edit(Context& x) {
    if (!x.arg(0)) return bad_param;
    const auto e = x.query(x.arg(0), avi_edit_stream.id);
    if (!e) return unsupported;
    if constexpr (Count == 1) return x.invoke(e.get(), Slot, x.arg(1));
    else if constexpr (Count == 3) return x.invoke(e.get(), Slot, x.arg(1), x.arg(2), x.arg(3));
    else return x.invoke(e.get(), Slot, x.arg(1), x.arg(2), x.arg(3), x.arg(4), x.arg(5));
}
Dword set_edit_info(Context& x, const StreamInfoW& i) {
    const auto e = x.query(x.arg(0), avi_edit_stream.id);
    if (!e) return unsupported;
    Scratch memory(x, sizeof(i));
    x.memory.write(memory, i);
    return Dword(x.invoke(e.get(), 7, memory, sizeof(i)));
}
template<bool Wide> Va EditStreamSetInfo(Context& x) {
    const auto size = x.i32(2);
    if (size >= 0 && std::size_t(size) < (Wide ? sizeof(StreamInfoW) : sizeof(StreamInfo) + 64)) return bad_size;
    return set_edit_info(x, Wide ? x.memory.read<StreamInfoW>(x.arg(1)) : from_ansi(x, x.arg(1)));
}
template<bool Wide> Va EditStreamSetName(Context& x) {
    if (!x.arg(0)) return bad_param;
    auto i = stream_info(x, x.arg(0));
    const auto name = x.text(x.arg(1), Wide);
    std::fill(std::begin(i.name), std::end(i.name), u'\0');
    std::copy_n(name.begin(), std::min<std::size_t>(name.size(), 63), i.name);
    return set_edit_info(x, i);
}

Dword make_compressed(Context& x, Va source, const Options& options, Ptr& out) {
    const auto i = stream_info(x, source);
    const bool raw = i.type == avi::type_video && (!options.handler || options.handler == fourcc('D', 'I', 'B', ' '));
    const bool same = raw || (i.type == avi::type_audio && !options.format) || (i.type != avi::type_video && i.type != avi::type_audio);
    if (same) {
        out = Ptr::add(x, source);
        return s_ok;
    }
    auto s = x.core.make<CompressStream>();
    s->stream = Ptr::add(x, source);
    s->options = options;
    if (i.type == avi::type_audio) s->wanted = read_array<Byte>(x.memory, options.format, options.format_size);
    out = Ptr::take(s->pointer(avi_stream));
    return s_ok;
}
Va AVIMakeCompressedStream(Context& x) {
    if (!x.arg(0) || !x.arg(1) || !x.arg(2)) return bad_param;
    x.put<Va>(0, 0);
    Ptr out;
    if (const auto hr = make_compressed(x, x.arg(1), x.memory.read<Options>(x.arg(2)), out)) return hr;
    x.put(0, out.detach());
    return s_ok;
}

Va AVIMakeFileFromStreams(Context& x) {
    if (!x.arg(0) || !x.arg(2) || x.i32(1) < 0) return bad_param;
    auto f = x.core.make<StreamsFile>();
    for (auto s : read_array<Va>(x.memory, x.arg(2), x.u32(1))) f->streams.push_back(Ptr::add(x, s));
    return x.give(x.arg(0), f, avi_file);
}

// Copies streams into a new file, compressing them as asked.
Dword save(Context& x, const std::u16string& path, Va progress, std::span<const Va> streams, std::span<const Va> options) {
    Ptr file;
    if (const auto hr = open_avi_file(x, path, 0x1011, file)) return hr;
    struct Track { Va source; StreamInfoW info; Ptr target; std::shared_ptr<Frames> frames; Long at; };
    std::vector<Track> tracks;
    Dword result = s_ok;
    for (std::size_t n = 0; n < streams.size() && !result; ++n) {
        Track t{streams[n], stream_info(x, streams[n]), {}, {}, 0};
        t.at = Long(t.info.start);
        Options o{};
        if (n < options.size() && options[n]) o = x.memory.read<Options>(options[n]);
        auto format = stream_format(x, t.source, t.at);
        if (t.info.type == avi::type_video && o.handler && o.handler != t.info.handler && format.size() >= 40) {
            BitmapHeader h;
            std::memcpy(&h, format.data(), sizeof(h));
            if (h.compression != bi_rgb) { // compressed another way: take it apart first
                t.frames = x.core.make<Frames>();
                t.frames->stream = Ptr::add(x, t.source);
                if ((result = t.frames->set(x, 0))) break;
                format = read_array<Byte>(x.memory, *t.frames->output, t.frames->header);
            }
        } else if (t.info.type == avi::type_video) {
            o.handler = 0; // as it is
        }
        auto info = t.info;
        if (o.handler) info.handler = o.handler;
        if (t.info.type == avi::type_audio && o.format && o.format_size >= 16) {
            const auto wave = Wave::read(x.memory, o.format);
            info.scale = info.sample_size = wave.align;
            info.rate = wave.average;
        }
        Scratch memory(x, sizeof(StreamInfoW) + 8);
        x.memory.write(memory + 8, info);
        if ((result = Dword(x.invoke(file.get(), 5, memory, memory + 8)))) break;
        const auto target = Ptr::take(x.memory.read<Va>(memory));
        if ((result = make_compressed(x, target.get(), o, t.target))) break;
        if ((result = set_stream_format(x, t.target.get(), t.at, format))) break;
        tracks.push_back(std::move(t));
    }
    // Interleave by time.
    double total = 0;
    for (const auto& t : tracks) total = std::max(total, t.info.rate ? double(t.info.length) * t.info.scale / t.info.rate : 0);
    int percent = -1;
    while (!result) {
        Track* next = nullptr;
        double earliest = 0;
        for (auto& t : tracks) {
            if (t.at >= Long(t.info.start + t.info.length)) continue;
            const double time = t.info.rate ? double(t.at) * t.info.scale / t.info.rate : 0;
            if (!next || time < earliest) { next = &t; earliest = time; }
        }
        if (!next) break;
        auto& t = *next;
        std::vector<Byte> data;
        Long count = 1;
        Dword flags = 0x10;
        if (t.frames) {
            const auto frame = t.frames->frame(x, t.at);
            if (!frame) { result = file_read; break; }
            const auto h = x.memory.read<BitmapHeader>(frame);
            data = read_array<Byte>(x.memory, frame + t.frames->header, image_bytes(h));
        } else {
            const auto want = t.info.sample_size ? std::max<Long>(1, Long(t.info.scale ? t.info.rate / t.info.scale / 2 : 1)) : 1;
            if ((result = read_stream(x, t.source, t.at, want, data, count))) break;
            if (count <= 0) { result = file_read; break; }
            if (t.info.type == avi::type_video && find_sample(x, t.source, t.at, find_previous | find_key) != t.at) flags = 0;
        }
        if ((result = write_stream(x, t.target.get(), t.at, count, data, flags))) break;
        t.at += count;
        if (const int now = total > 0 ? int(earliest * 100 / total) : 0; progress && now != percent) {
            percent = now;
            if (Dword(x.guest(progress, {Va(now)}))) result = user_abort;
        }
    }
    for (auto& t : tracks)
        if (t.frames) x.core.release(x, *t.frames);
    if (!result && progress && percent != 100) x.guest(progress, {100});
    tracks.clear();
    file.reset();
    return result;
}
template<bool Wide> Va AVISaveV(Context& x) {
    // (file, handler, callback, streams, streams[], options[])
    if (!x.arg(0) || !x.arg(4) || x.i32(3) <= 0) return bad_param;
    const auto n = x.u32(3);
    return save(x, x.text(x.arg(0), Wide), x.arg(2), read_array<Va>(x.memory, x.arg(4), n),
                x.arg(5) ? read_array<Va>(x.memory, x.arg(5), n) : std::vector<Va>{});
}
template<bool Wide> Va AVISave(Context& x) {
    // (file, handler, callback, streams, stream, options, ...)
    if (!x.arg(0) || x.i32(3) <= 0) return bad_param;
    std::vector<Va> streams, options;
    for (Dword i = 0; i < std::min(x.u32(3), 32u); ++i) {
        streams.push_back(x.arg(4 + 2 * i));
        options.push_back(x.arg(5 + 2 * i));
    }
    return save(x, x.text(x.arg(0), Wide), x.arg(2), streams, options);
}

Va AVISaveOptions(Context& x) {
    // (window, flags, streams, streams[], options[]): the video streams one by one
    if (!x.arg(4) || x.i32(2) <= 0) return 0;
    const auto streams = x.arg(3) ? read_array<Va>(x.memory, x.arg(3), x.u32(2)) : std::vector<Va>(x.u32(2));
    const auto options = read_array<Va>(x.memory, x.arg(4), x.u32(2));
    for (std::size_t n = 0; n < streams.size(); ++n) {
        if (!options[n]) continue;
        auto o = x.memory.read<Options>(options[n]);
        const auto info = streams[n] ? stream_info(x, streams[n]) : StreamInfoW{};
        if (streams[n] && info.type != avi::type_video) continue;
        Scratch vars(x, 96 + 2048);
        x.memory.write<Dword>(vars, 96);
        if (o.flags & 8) {
            x.memory.write<Dword>(vars + 4, 1);
            x.memory.write<Dword>(vars + 20, o.handler);
            x.memory.write<Dword>(vars + 60, o.key_every);
            x.memory.write<Dword>(vars + 68, o.quality);
        }
        const auto format = streams[n] ? stream_format(x, streams[n], Long(info.start)) : std::vector<Byte>{};
        if (!format.empty() && format.size() <= 2048) x.memory.write(vars + 96, format.data(), format.size());
        const auto choose = x.system("msvfw32.dll", "ICCompressorChoose", x.arg(0), x.u32(1), format.empty() ? 0 : vars + 96, 0, vars, 0);
        if (!Dword(choose)) return 0;
        o.type = avi::type_video;
        o.handler = x.memory.read<Dword>(vars + 20);
        o.key_every = x.memory.read<Dword>(vars + 60);
        o.quality = x.memory.read<Dword>(vars + 68);
        o.flags |= 8 | (o.key_every ? 4 : 0); // AVICOMPRESSF_VALID, KEYFRAMES
        x.memory.write(options[n], o);
        x.system("msvfw32.dll", "ICCompressorFree", vars);
    }
    return 1;
}
Va AVISaveOptionsFree(Context& x) {
    if (x.i32(0) < 0 || !x.arg(1)) return bad_param;
    for (const auto p : read_array<Va>(x.memory, x.arg(1), x.u32(0))) {
        if (!p) continue;
        auto o = x.memory.read<Options>(p);
        if (o.format) x.kernel("GlobalFree", o.format);
        if (o.params) x.kernel("GlobalFree", o.params);
        o.format = o.params = 0;
        o.format_size = o.params_size = 0;
        o.flags &= ~8u;
        x.memory.write(p, o);
    }
    return s_ok;
}

template<bool Wide> Va AVIBuildFilter(Context& x) {
    const auto room = x.i32(1);
    if (!x.arg(0) || room < 2) return bad_param;
    std::u16string text;
    for (std::u16string_view part : {u"All multimedia files", u"*.avi;*.wav", u"AVI files (*.avi)", u"*.avi", u"Wave files (*.wav)", u"*.wav",
                                     u"All files (*.*)", u"*.*"}) {
        text += part;
        text += u'\0';
    }
    text += u'\0';
    const std::size_t characters = Wide ? std::size_t(room) / 2 : std::size_t(room); // the size is in bytes
    if (text.size() > characters) return small_buffer;
    if constexpr (Wide) {
        x.memory.write(x.arg(0), text.data(), 2 * text.size());
    } else {
        const std::string narrow(text.begin(), text.end());
        x.memory.write(x.arg(0), narrow.data(), narrow.size());
    }
    return s_ok;
}

Va clipboard_get(Context& x) { x.put<Va>(0, 0); return no_data; }
Va clipboard_make(Context& x) { x.put<Va>(2, 0); return no_data; }
Va clipboard_put(Context&) { return unsupported; }

} // namespace

#define AVI(name) {"avifil32.dll", #name, name}
#define AVI_AW(name) {"avifil32.dll", #name "A", name<false>}, {"avifil32.dll", #name "W", name<true>}
std::span<const Export> avifile_exports() {
    static constexpr Export exports[] = {
        AVI(AVIFileInit), AVI(AVIFileExit),
        {"avifil32.dll", "AVIFileOpen", file_open_call<false>}, {"avifil32.dll", "AVIFileOpenA", file_open_call<false>},
        {"avifil32.dll", "AVIFileOpenW", file_open_call<true>},
        {"avifil32.dll", "AVIFileAddRef", forward<1, 0>}, {"avifil32.dll", "AVIFileRelease", release_call},
        {"avifil32.dll", "AVIFileInfo", AVIFileInfoA}, AVI(AVIFileInfoA), {"avifil32.dll", "AVIFileInfoW", forward<3, 2>},
        {"avifil32.dll", "AVIFileGetStream", forward<4, 3>}, {"avifil32.dll", "AVIFileCreateStream", AVIFileCreateStreamA},
        AVI(AVIFileCreateStreamA), {"avifil32.dll", "AVIFileCreateStreamW", forward<5, 2>},
        {"avifil32.dll", "AVIFileWriteData", forward<6, 3>}, {"avifil32.dll", "AVIFileReadData", forward<7, 3>},
        {"avifil32.dll", "AVIFileEndRecord", forward<8, 0>},
        {"avifil32.dll", "AVIStreamAddRef", forward<1, 0>}, {"avifil32.dll", "AVIStreamRelease", release_call},
        AVI(AVIStreamCreate), {"avifil32.dll", "AVIStreamInfo", AVIStreamInfoA}, AVI(AVIStreamInfoA),
        {"avifil32.dll", "AVIStreamInfoW", forward<4, 2>}, AVI(AVIStreamFindSample),
        {"avifil32.dll", "AVIStreamReadFormat", forward<6, 3>}, {"avifil32.dll", "AVIStreamSetFormat", forward<7, 3>},
        {"avifil32.dll", "AVIStreamRead", forward<8, 6>}, {"avifil32.dll", "AVIStreamWrite", forward<9, 7>},
        {"avifil32.dll", "AVIStreamReadData", forward<11, 3>}, {"avifil32.dll", "AVIStreamWriteData", forward<12, 3>},
        AVI(AVIStreamStart), AVI(AVIStreamLength), AVI(AVIStreamSampleToTime), AVI(AVIStreamTimeToSample),
        {"avifil32.dll", "AVIStreamBeginStreaming", streaming<3>}, {"avifil32.dll", "AVIStreamEndStreaming", streaming<4>},
        AVI(AVIStreamGetFrameOpen), AVI(AVIStreamGetFrame), AVI(AVIStreamGetFrameClose),
        {"avifil32.dll", "AVIStreamOpenFromFile", open_from_file<false>}, {"avifil32.dll", "AVIStreamOpenFromFileA", open_from_file<false>},
        {"avifil32.dll", "AVIStreamOpenFromFileW", open_from_file<true>},
        AVI(CreateEditableStream), {"avifil32.dll", "EditStreamCut", edit<3, 3>}, {"avifil32.dll", "EditStreamCopy", edit<4, 3>},
        {"avifil32.dll", "EditStreamPaste", edit<5, 5>}, {"avifil32.dll", "EditStreamClone", edit<6, 1>},
        {"avifil32.dll", "EditStreamSetInfo", EditStreamSetInfo<false>}, AVI_AW(EditStreamSetInfo),
        {"avifil32.dll", "EditStreamSetName", EditStreamSetName<false>}, AVI_AW(EditStreamSetName),
        AVI(AVIMakeCompressedStream), AVI(AVIMakeFileFromStreams),
        {"avifil32.dll", "AVISave", AVISave<false>}, AVI_AW(AVISave), {"avifil32.dll", "AVISaveV", AVISaveV<false>}, AVI_AW(AVISaveV),
        AVI(AVISaveOptions), AVI(AVISaveOptionsFree), {"avifil32.dll", "AVIBuildFilter", AVIBuildFilter<false>}, AVI_AW(AVIBuildFilter),
        {"avifil32.dll", "AVIClearClipboard", [](Context&) -> Va { return s_ok; }}, {"avifil32.dll", "AVIGetFromClipboard", clipboard_get},
        {"avifil32.dll", "AVIMakeStreamFromClipboard", clipboard_make}, {"avifil32.dll", "AVIPutFileOnClipboard", clipboard_put},
    };
    return exports;
}

std::span<const Class> avifile_classes() {
    static constexpr Class classes[] = {
        {class_avi, [](Context& x) -> std::shared_ptr<Object> { return x.core.make<AviFile>(); }},
        {class_wave, [](Context& x) -> std::shared_ptr<Object> { return x.core.make<WaveFile>(); }},
    };
    return classes;
}

} // namespace transmute::win64::media
