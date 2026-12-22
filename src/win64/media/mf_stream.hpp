#pragma once

#include "win64/media/mf.hpp"

// What the byte streams of Media Foundation have in common.
namespace transmute::win64::media::mf {

enum : Dword { can_read = 1, can_write = 2, can_seek = 4, slow_seek = 0x100, partly_here = 0x200, no_network = 0x800 };
constexpr Dword e_unknown_length = mf_error(0x36fb), e_not_seekable = mf_error(0x36ee);
constexpr Dword stream_queue = multithreaded_queue; // reads may wait for long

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
        if (hr == e_unknown_length) return x.put(1, Dword(0)), s_ok;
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
        run_later(x, stream_queue, [self = std::static_pointer_cast<ByteStream>(shared_from_this()), result, done, write, data = x.arg(1), size = x.u32(2)](Context& x) {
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

// A byte stream for a web address, for the schemes http and https and for
// those that mean one of them. False for other schemes.
bool is_web_scheme(std::u16string_view scheme);
Dword open_web_stream(Context& x, const std::u16string& url, Ptr& out);

} // namespace transmute::win64::media::mf
