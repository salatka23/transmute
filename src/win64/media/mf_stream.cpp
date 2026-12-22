#include "win64/media/mf.hpp"

#include <algorithm>
#include <cstring>

// Byte streams on files and on IStream, and IStream on byte streams.
namespace transmute::win64::media::mf {
namespace {

enum : Dword { can_read = 1, can_write = 2, can_seek = 4, no_network = 0x800 };
constexpr Dword io_queue = multithreaded_queue; // reads may wait for long

struct Transfer { Dword done{}; bool write{}; };

struct ByteStream : Object, Attributes {
    Va position{};
    bool closed{};

    // Moves bytes between a place of the stream and guest memory.
    virtual Dword move(Context& x, bool write, Va at, Va data, Dword size, Dword& done) = 0;
    virtual Dword capabilities() const = 0;
    virtual Dword length(Context& x, Va& size) = 0;
    virtual Dword resize(Context& x, Va size) = 0;
    virtual void flush(Context&) {}
    virtual void close(Context&) {}
    void closing(Context& x) override { close(x); }
    std::vector<const Interface*> interfaces() const override { return {&byte_stream_type, &attributes_type}; }

    Va GetCapabilities(Context& x) { return x.put(1, capabilities()) ? s_ok : e_invalid_arg; }
    Va GetLength(Context& x) {
        if (!x.arg(1)) return e_invalid_arg;
        Va size{};
        const auto hr = length(x, size);
        if (!failed(hr)) x.put(1, size);
        return hr;
    }
    Va SetLength(Context& x) { return resize(x, x.arg(1)); }
    Va GetCurrentPosition(Context& x) { return x.put(1, position) ? s_ok : e_invalid_arg; }
    Va SetCurrentPosition(Context& x) { return position = x.arg(1), s_ok; }
    Va IsEndOfStream(Context& x) {
        if (!x.arg(1)) return e_invalid_arg;
        Va size{};
        const auto hr = length(x, size);
        if (!failed(hr)) x.put(1, Dword(position >= size));
        return hr;
    }
    Dword transfer(Context& x, bool write, Va data, Dword size, Dword& done) {
        // Others may move the position while this waits.
        const auto at = position;
        const auto hr = move(x, write, at, data, size, done);
        position = at + done;
        return hr;
    }
    Va run(Context& x, bool write) {
        if (!x.arg(1) || !x.arg(3)) return e_invalid_arg;
        Dword done{};
        const auto hr = transfer(x, write, x.arg(1), x.u32(2), done);
        x.put(3, done);
        return hr;
    }
    Va begin(Context& x, bool write) {
        if (!x.arg(1) || !x.arg(3)) return e_invalid_arg;
        const auto result = make_result(x, pointer(byte_stream_type), x.arg(3), x.arg(4));
        auto done = std::make_shared<Transfer>(Transfer{0, write});
        result->payload = done;
        run_later(x, io_queue, [self = std::static_pointer_cast<ByteStream>(shared_from_this()), result, done, write, data = x.arg(1), size = x.u32(2)](Context& x) {
            const auto hr = self->transfer(x, write, data, size, done->done);
            complete(x, result, hr);
            x.core.release(x, *result);
        });
        return s_ok;
    }
    Va end(Context& x, bool write) {
        const auto result = x.core.as<AsyncResult>(x.arg(1));
        if (!result || !x.arg(2)) return e_invalid_arg;
        const auto done = std::static_pointer_cast<Transfer>(result->payload);
        if (!done || done->write != write) return e_invalid_arg;
        x.put(2, done->done);
        return result->status(x);
    }
    Va Read(Context& x) { return run(x, false); }
    Va BeginRead(Context& x) { return begin(x, false); }
    Va EndRead(Context& x) { return end(x, false); }
    Va Write(Context& x) { return run(x, true); }
    Va BeginWrite(Context& x) { return begin(x, true); }
    Va EndWrite(Context& x) { return end(x, true); }
    Va Seek(Context& x) {
        position = (x.u32(1) == 1 ? position : 0) + x.arg(2); // msoCurrent, msoBegin
        x.put(4, position);
        return s_ok;
    }
    Va Flush(Context& x) { return flush(x), s_ok; }
    Va Close(Context& x) { return close(x), s_ok; }
};

constexpr Method byte_stream_methods[] = {
    MEDIA_METHOD(ByteStream, GetCapabilities), MEDIA_METHOD(ByteStream, GetLength), MEDIA_METHOD(ByteStream, SetLength),
    MEDIA_METHOD(ByteStream, GetCurrentPosition), MEDIA_METHOD(ByteStream, SetCurrentPosition), MEDIA_METHOD(ByteStream, IsEndOfStream),
    MEDIA_METHOD(ByteStream, Read), MEDIA_METHOD(ByteStream, BeginRead), MEDIA_METHOD(ByteStream, EndRead), MEDIA_METHOD(ByteStream, Write),
    MEDIA_METHOD(ByteStream, BeginWrite), MEDIA_METHOD(ByteStream, EndWrite), MEDIA_METHOD(ByteStream, Seek), MEDIA_METHOD(ByteStream, Flush),
    MEDIA_METHOD(ByteStream, Close),
};

// ---- Files -------------------------------------------------------------

struct FileStream : ByteStream {
    Va handle{};
    Dword rights{};

    std::vector<const Interface*> interfaces() const override;
    Va GetService(Context&) { return e_service; }

    // The offset goes with every request, as several threads may read.
    Dword move(Context& x, bool write, Va at, Va data, Dword size, Dword& done) override {
        if (!handle) return e_invalid_request;
        const Scratch s(x, 40); // OVERLAPPED and the count
        const std::array<Va, 4> request{0, 0, at, 0};
        x.memory.write(s, request);
        const bool ok = Dword(x.kernel(write ? "WriteFile" : "ReadFile", handle, data, size, s + 32, s));
        const auto error = x.call.error();
        done = x.memory.read<Dword>(s + 32);
        return ok || (!write && error == 38) ? s_ok : hresult(error); // ERROR_HANDLE_EOF
    }
    Dword capabilities() const override { return can_seek | no_network | (rights & 1 ? can_read : 0) | (rights & 2 ? can_write : 0); }
    Dword length(Context& x, Va& size) override {
        const Scratch s(x, 8);
        if (!Dword(x.kernel("GetFileSizeEx", handle, s))) return hresult(x.call.error());
        size = x.memory.read<Va>(s);
        return s_ok;
    }
    Dword resize(Context& x, Va size) override {
        const Scratch s(x, 8); // FileEndOfFileInfo
        x.memory.write<Va>(s, size);
        return Dword(x.kernel("SetFileInformationByHandle", handle, 6, s, 8)) ? s_ok : hresult(x.call.error());
    }
    void flush(Context& x) override { x.kernel("FlushFileBuffers", handle); }
    void close(Context& x) override { x.close(std::exchange(handle, 0)); }
};
constexpr Method get_service_methods[] = {MEDIA_METHOD(FileStream, GetService)};
constexpr Interface file_service_type{"IMFGetService.File", iid_get_service, nullptr, get_service_methods};

std::vector<const Interface*> FileStream::interfaces() const { return {&byte_stream_type, &attributes_type, &file_service_type}; }

// ---- IStream -----------------------------------------------------------

struct WrappedStream : ByteStream {
    Ptr stream;

    Dword seek(Context& x, Va at) { return Dword(x.invoke(stream.get(), 5, at, 0, 0)); }
    Dword move(Context& x, bool write, Va at, Va data, Dword size, Dword& done) override {
        if (const auto hr = seek(x, at); failed(hr)) return hr;
        const Scratch s(x, 8);
        const auto hr = Dword(x.invoke(stream.get(), write ? 4 : 3, data, size, s));
        done = x.memory.read<Dword>(s);
        return failed(hr) ? hr : s_ok;
    }
    Dword capabilities() const override { return can_read | can_seek; }
    Dword length(Context& x, Va& size) override {
        const Scratch s(x, 80); // STATSTG
        const auto hr = Dword(x.invoke(stream.get(), 12, s, 1)); // STATFLAG_NONAME
        size = x.memory.read<Va>(s + 16);
        return hr;
    }
    Dword resize(Context& x, Va size) override { return Dword(x.invoke(stream.get(), 6, size)); }
    void flush(Context& x) override { x.invoke(stream.get(), 8, 0); }
};

// IStream on a byte stream.
struct StreamOnBytes : Object {
    Ptr stream;
    std::vector<const Interface*> interfaces() const override;

    Va Read(Context& x) { return move(x, 9); }
    Va Write(Context& x) { return move(x, 12); }
    Va move(Context& x, unsigned slot) {
        const Scratch s(x, 8);
        const auto hr = Dword(x.invoke(stream.get(), slot, x.arg(1), x.arg(2), s));
        const auto done = x.memory.read<Dword>(s);
        x.put(3, done);
        return failed(hr) ? hr : slot == 9 && done < x.u32(2) ? s_false : s_ok;
    }
    Va number(Context& x, unsigned slot) {
        const Scratch s(x, 8);
        x.invoke(stream.get(), slot, s);
        return x.memory.read<Va>(s);
    }
    Va Seek(Context& x) {
        const auto origin = x.u32(2);
        if (origin > 2) return 0x80030001; // STG_E_INVALIDFUNCTION
        const auto base = origin == 0 ? 0 : number(x, origin == 1 ? 6 : 4);
        const auto at = std::int64_t(base) + std::int64_t(x.arg(1));
        if (at < 0) return 0x80030001;
        const auto hr = Dword(x.invoke(stream.get(), 7, Va(at)));
        if (!failed(hr)) x.put(3, Va(at));
        return hr;
    }
    Va SetSize(Context& x) { return Dword(x.invoke(stream.get(), 5, x.arg(1))); }
    Va CopyTo(Context& x) {
        if (!x.arg(1)) return 0x80030009; // STG_E_INVALIDPOINTER
        constexpr Dword piece = 0x10000;
        const Scratch s(x, piece + 16);
        Va in{}, out{};
        for (Va left = x.arg(2); left;) {
            const auto hr = Dword(x.invoke(stream.get(), 9, s + 16, std::min<Va>(left, piece), s));
            const auto got = x.memory.read<Dword>(s);
            if (failed(hr)) return hr;
            if (!got) break;
            in += got;
            left -= got;
            if (const auto written = Dword(x.invoke(x.arg(1), 4, s + 16, got, s + 8)); failed(written)) return written;
            out += x.memory.read<Dword>(s + 8);
        }
        x.put(3, in);
        x.put(4, out);
        return s_ok;
    }
    Va Commit(Context& x) { return Dword(x.invoke(stream.get(), 16)); }
    Va Revert(Context&) { return s_ok; }
    Va LockRegion(Context&) { return 0x80030001; }
    Va UnlockRegion(Context&) { return 0x80030001; }
    Va Stat(Context& x) {
        if (!x.arg(1)) return 0x80030009;
        const auto size = number(x, 4);
        const auto caps = Dword(number(x, 3));
        std::array<Byte, 80> s{};
        const Dword type = 2, mode = caps & can_write ? caps & can_read ? 2 : 1 : 0;
        std::memcpy(s.data() + 8, &type, 4);
        std::memcpy(s.data() + 16, &size, 8);
        std::memcpy(s.data() + 48, &mode, 4);
        x.put(1, s);
        return s_ok;
    }
};
constexpr Method stream_methods[] = {
    MEDIA_METHOD(StreamOnBytes, Read), MEDIA_METHOD(StreamOnBytes, Write), MEDIA_METHOD(StreamOnBytes, Seek), MEDIA_METHOD(StreamOnBytes, SetSize),
    MEDIA_METHOD(StreamOnBytes, CopyTo), MEDIA_METHOD(StreamOnBytes, Commit), MEDIA_METHOD(StreamOnBytes, Revert), MEDIA_METHOD(StreamOnBytes, LockRegion),
    MEDIA_METHOD(StreamOnBytes, UnlockRegion), MEDIA_METHOD(StreamOnBytes, Stat), MEDIA_MISSING(Clone),
};
constexpr Interface stream_type{"IStream.MF", iid_stream, nullptr, stream_methods};
std::vector<const Interface*> StreamOnBytes::interfaces() const { return {&stream_type}; }

// ---- Exports -----------------------------------------------------------

Va create_file(Context& x) {
    if (!x.arg(3) || !x.arg(4)) return e_pointer;
    Ptr stream;
    const auto hr = open_file_stream(x, x.u32(0), x.u32(1), x.u32(2), x.text(x.arg(3), true), stream);
    x.put(4, stream.detach());
    return hr;
}

Va create_temp_file(Context& x) {
    if (!x.arg(3)) return e_pointer;
    const Scratch s(x, 4 * 260);
    x.kernel("GetTempPathW", 260, s);
    const Scratch prefix(x, 8);
    x.memory.write(prefix, std::array<char16_t, 3>{u'm', u'f', 0});
    if (!Dword(x.kernel("GetTempFileNameW", s, prefix, 0, s + 520))) return hresult(x.call.error());
    const auto path = x.text(s + 520, true);
    x.kernel("DeleteFileW", s + 520);
    Ptr stream;
    const auto hr = open_file_stream(x, x.u32(0), x.u32(1), x.u32(2), path, stream);
    x.put(3, stream.detach());
    return hr;
}

struct Opened { Ptr stream; bool canceled{}; };
Va begin_create_file(Context& x) {
    if (!x.arg(3) || !x.arg(4)) return e_pointer;
    const auto result = make_result(x, 0, x.arg(4), x.arg(5));
    const auto opened = std::make_shared<Opened>();
    result->payload = opened;
    if (x.arg(6)) {
        result->add_ref();
        x.put(6, pointer(*result));
    }
    run_later(x, io_queue, [result, opened, access = x.u32(0), mode = x.u32(1), flags = x.u32(2), path = x.text(x.arg(3), true)](Context& x) {
        Dword hr = e_abort;
        if (!opened->canceled) hr = open_file_stream(x, access, mode, flags, path, opened->stream);
        complete(x, result, hr);
        x.core.release(x, *result);
    });
    return s_ok;
}
Va end_create_file(Context& x) {
    const auto result = x.core.as<AsyncResult>(x.arg(0));
    if (!result || !x.arg(1)) return e_invalid_arg;
    const auto opened = std::static_pointer_cast<Opened>(result->payload);
    if (!opened) return e_invalid_arg;
    x.put(1, opened->stream.detach());
    return result->status(x);
}
Va cancel_create_file(Context& x) {
    const auto result = x.core.as<AsyncResult>(x.arg(0));
    if (!result) return e_invalid_arg;
    if (const auto opened = std::static_pointer_cast<Opened>(result->payload)) opened->canceled = true;
    return s_ok;
}

Va wrap_stream(Context& x) {
    if (!x.arg(0) || !x.arg(1)) return e_pointer;
    auto stream = x.query(x.arg(0), iid_stream);
    if (!stream) return e_no_interface;
    const auto s = x.core.make<WrappedStream>();
    s->stream = std::move(stream);
    s->seek(x, 0); // where the byte stream starts, too
    return x.give(x.arg(1), s, byte_stream_type);
}
Dword stream_on(Context& x, const Guid& id, unsigned out) {
    if (!x.arg(0) || !x.arg(out)) return e_pointer;
    const auto s = x.core.make<StreamOnBytes>();
    s->stream = Ptr::add(x, x.arg(0));
    return x.give(x.arg(out), s, id);
}
Va unwrap_stream(Context& x) { return stream_on(x, iid_stream, 1); }
Va unwrap_stream_ex(Context& x) { return stream_on(x, x.id(1), 2); }

Va path_from_url(Context& x) {
    if (!x.arg(0) || !x.arg(1)) return e_pointer;
    const auto path = url_path(x, x.text(x.arg(0), true));
    if (!path) return e_invalid_arg;
    x.put(1, x.task_string(*path));
    return s_ok;
}

constexpr Name plat = "mfplat.dll";
constexpr Export exports[] = {
    {plat, "MFCreateFile", create_file}, {plat, "MFCreateTempFile", create_temp_file}, {plat, "MFBeginCreateFile", begin_create_file},
    {plat, "MFEndCreateFile", end_create_file}, {plat, "MFCancelCreateFile", cancel_create_file},
    {plat, "MFCreateMFByteStreamOnStream", wrap_stream}, {plat, "MFCreateMFByteStreamOnStreamEx", wrap_stream},
    {plat, "MFCreateStreamOnMFByteStream", unwrap_stream}, {plat, "MFCreateStreamOnMFByteStreamEx", unwrap_stream_ex},
    {plat, "MFCreatePathFromURL", path_from_url},
};

} // namespace

constexpr Interface byte_stream_type{"IMFByteStream", iid_byte_stream, nullptr, byte_stream_methods};

Dword open_file_stream(Context& x, Dword access, Dword mode, Dword flags, const std::u16string& path, Ptr& out) {
    if (!(access & 3) || mode > 4) return e_invalid_arg;
    constexpr std::array<Dword, 5> dispositions{3, 1, 2, 4, 2}; // open existing, create new, create always, open always
    const Dword rights = (access & 1 ? 0x80000000 : 0) | (access & 2 ? 0x40000000 : 0);
    const Dword share = access & 2 ? 5 : flags & 2 ? 7 : 5; // to read and to delete, and to write as wanted
    const Scratch name(x, 2 * path.size() + 2);
    x.memory.write(name, path.c_str(), 2 * path.size() + 2);
    const auto handle = x.kernel("CreateFileW", name, rights, share, 0, dispositions[mode], 0x80, 0);
    if (handle == ~Va{}) return hresult(x.call.error());
    const auto s = x.core.make<FileStream>();
    s->handle = handle;
    s->rights = access;
    s->items.set(stream_origin_name, Value::string(path));
    const Scratch time(x, 8);
    if (Dword(x.kernel("GetFileTime", handle, 0, 0, time))) {
        const auto stamp = x.memory.read<std::array<Byte, 8>>(time);
        s->items.set(stream_modified, Value::bytes({stamp.begin(), stamp.end()}));
    }
    if (mode == 3) s->length(x, s->position); // MF_OPENMODE_APPEND_IF_EXIST
    out = Ptr::take(s->pointer(byte_stream_type));
    return s_ok;
}

std::optional<std::u16string> url_path(Context& x, const std::u16string& url) {
    constexpr std::u16string_view scheme = u"file:";
    if (url.size() < scheme.size() || !std::ranges::equal(std::u16string_view(url).substr(0, scheme.size()), scheme, [](char16_t a, char16_t b) {
            return (a >= u'A' && a <= u'Z' ? char16_t(a + 32) : a) == b;
        })) return {};
    const auto limit = url.size() + 8;
    const Scratch s(x, 4 * limit + 8);
    x.memory.write(s, url.c_str(), 2 * url.size() + 2);
    const Va path = s + 2 * limit, count = s + 4 * limit;
    x.memory.write(count, Dword(limit));
    if (failed(Dword(x.system("shlwapi.dll", "PathCreateFromUrlW", s, path, count, 0)))) return {};
    return x.text(path, true);
}

StreamReader::StreamReader(Context& x, Va stream) : stream_(Ptr::add(x, stream)) {
    const Scratch s(x, 8);
    if (!failed(Dword(x.invoke(stream, 4, s)))) size_ = x.memory.read<Va>(s);
}
std::size_t StreamReader::fetch(Context& x, Va at, std::span<Byte> out) {
    if (at >= size_) return 0;
    if (failed(Dword(x.invoke(stream_.get(), 7, at)))) return 0;
    const Scratch s(x, out.size() + 16);
    std::size_t done{};
    while (done < out.size()) {
        x.memory.write<Dword>(s, 0);
        if (failed(Dword(x.invoke(stream_.get(), 9, s + 16, Dword(out.size() - done), s)))) break;
        const auto got = std::min<std::size_t>(x.memory.read<Dword>(s), out.size() - done);
        if (!got) break;
        x.memory.read(s + 16, out.data() + done, got);
        done += got;
    }
    return done;
}
std::vector<Byte> StreamReader::bytes(Context& x, Va at, std::size_t count) {
    count = at < size_ ? std::min<Va>(count, size_ - at) : 0;
    std::vector<Byte> out(count);
    constexpr std::size_t window = 0x10000;
    if (count >= window) {
        out.resize(fetch(x, at, out));
        return out;
    }
    if (count && (at < start_ || at + count > start_ + kept_.size())) {
        std::vector<Byte> next(std::min<Va>(window, size_ - at));
        next.resize(fetch(x, at, next));
        start_ = at;
        kept_ = std::move(next);
    }
    if (!count) return out;
    const auto skip = std::min<std::size_t>(at - start_, kept_.size());
    out.resize(std::min(count, kept_.size() - skip));
    std::memcpy(out.data(), kept_.data() + skip, out.size());
    return out;
}

} // namespace transmute::win64::media::mf

namespace transmute::win64::media {
std::span<const Export> mf_stream_exports() { return mf::exports; }
} // namespace transmute::win64::media
