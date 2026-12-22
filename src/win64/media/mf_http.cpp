#include "win64/media/mf_stream.hpp"

#include <algorithm>
#include <cstring>
#include <map>

#include <fcntl.h>
#include <paths.h>
#include <unistd.h>

// The byte stream for a web address. WinINet makes the requests. What has
// come stays in a file without a name, so going back costs nothing. A server
// that can send parts of a file is asked for the part that is wanted; from
// any other, everything before that place is loaded, too. Data is loaded when
// it is read, not ahead of that.
namespace transmute::win64::media::mf {
namespace {

constexpr Dword e_server_not_found = 0xc00d0035, e_file_not_found = 0xc00d001a, e_name_not_resolved = 0x80072ee7; // NS_E_*, WININET_E_*
constexpr Dword e_network_read = mf_error(0x426a), e_bad_request = mf_error(0x427f), e_server_error = mf_error(0x4280),
                e_not_admitted = mf_error(0x4285), e_server_unavailable = mf_error(0x428e);

Dword answer_error(Dword status) {
    switch (status) {
    case 401: case 403: case 407: return e_not_admitted;
    case 404: case 410: return e_file_not_found;
    case 503: return e_server_unavailable;
    default: return status >= 500 ? e_server_error : e_bad_request;
    }
}

// Which parts of the file are here.
class Parts {
    std::map<Va, Va> list_; // start and end
public:
    void add(Va start, Va end) {
        auto next = list_.upper_bound(start);
        if (next != list_.begin() && std::prev(next)->second >= start) start = (--next)->first;
        while (next != list_.end() && next->first <= end) {
            end = std::max(end, next->second);
            next = list_.erase(next);
        }
        list_[start] = end;
    }
    void drop_before(Va place) {
        while (!list_.empty() && list_.begin()->first < place) {
            const auto end = list_.begin()->second;
            list_.erase(list_.begin());
            if (end > place) list_[place] = end;
        }
    }
    // The end of the part that holds a place, or the place itself.
    Va here_until(Va place) const {
        const auto next = list_.upper_bound(place);
        return next == list_.begin() ? place : std::max(place, std::prev(next)->second);
    }
    const std::map<Va, Va>& list() const { return list_; }
};

struct HttpStream : ByteStream {
    std::u16string url;
    Va session{}, request{}, turn{}; // turn: an event for the one that may use the connection
    Va place{};                      // of the next byte of the request
    bool ranges{};
    std::optional<Va> size;
    Parts parts;
    int file{-1};

    ~HttpStream() override { if (file >= 0) ::close(file); }
    std::vector<const Interface*> interfaces() const override;

    // ---- Requests

    std::optional<std::u16string> header(Context& x, const char16_t* name) const {
        std::array<char16_t, 2048> text{};
        std::char_traits<char16_t>::copy(text.data(), name, std::char_traits<char16_t>::length(name));
        const Scratch s(x, sizeof text + 8);
        x.memory.write(s, text);
        x.memory.write<Dword>(s + sizeof text, sizeof text);
        if (!Dword(x.system("wininet.dll", "HttpQueryInfoW", request, 0xffff, s, s + sizeof text, 0))) return {}; // HTTP_QUERY_CUSTOM
        return x.text(s, true);
    }
    static std::optional<Va> number(std::u16string_view text) {
        Va v{};
        std::size_t digits{};
        for (; digits < text.size() && digits < 18 && text[digits] >= u'0' && text[digits] <= u'9'; ++digits) v = v * 10 + (text[digits] - u'0');
        return digits ? std::optional(v) : std::nullopt;
    }
    void hang_up(Context& x) {
        if (const auto old = std::exchange(request, 0)) x.system("wininet.dll", "InternetCloseHandle", old);
    }
    // Asks for the file from a place on.
    Dword ask(Context& x, Va from) {
        hang_up(x);
        if (closed) return e_invalid_request;
        const auto text = [&](const std::u16string& t) {
            Scratch s(x, 2 * t.size() + 2);
            x.memory.write(s, t.c_str(), 2 * t.size() + 2);
            return s;
        };
        std::u16string part = u"Range: bytes=";
        for (const char c : std::to_string(from)) part += char16_t(c);
        part += u"-\r\n";
        // INTERNET_FLAG_RELOAD, _NO_CACHE_WRITE and _NO_UI
        const auto made = x.system("wininet.dll", "InternetOpenUrlW", session, text(url), text(part), Dword(part.size()), 0x84000200, 0);
        if (!made) return hresult(x.call.error());
        request = made;
        if (closed) return hang_up(x), e_invalid_request;
        const Scratch s(x, 8);
        x.memory.write(s, std::array<Dword, 2>{0, 4});
        x.system("wininet.dll", "HttpQueryInfoW", request, 0x20000013, s, s + 4, 0); // the status code as a number
        const auto status = x.memory.read<Dword>(s);
        if (status == 206) {
            // "bytes 0-99/1000", or "*" for a size nobody knows
            const auto range = header(x, u"Content-Range").value_or(u"");
            const auto start = range.find_first_of(u"0123456789"), slash = range.find(u'/');
            if (start == range.npos || slash == range.npos || number(std::u16string_view(range).substr(start)) != from) return hang_up(x), e_network_read;
            if (const auto all = number(std::u16string_view(range).substr(slash + 1))) size = all;
            ranges = true;
            place = from;
            return s_ok;
        }
        if (status == 416 && !from) return hang_up(x), size = 0, s_ok; // no first byte: the file is empty
        if (status != 200) return hang_up(x), answer_error(status);
        ranges = false;
        place = 0;
        if (const auto all = header(x, u"Content-Length")) size = number(*all);
        return s_ok;
    }
    Dword open(Context& x) {
        std::string name = _PATH_TMP "transmute-stream-XXXXXX";
        file = ::mkstemp(name.data());
        if (file < 0) return hresult(112); // ERROR_DISK_FULL
        ::unlink(name.c_str());
        ::fcntl(file, F_SETFD, FD_CLOEXEC);
        turn = x.make_event(false, true);
        const std::u16string_view agent = u"MediaFoundation/12.0";
        const Scratch s(x, 2 * agent.size() + 2);
        x.memory.write(s, agent.data(), 2 * agent.size());
        x.memory.write<char16_t>(s + 2 * agent.size(), 0);
        session = x.system("wininet.dll", "InternetOpenW", s, 0, 0, 0, 0);
        if (!session) return hresult(x.call.error());
        if (const auto hr = ask(x, 0); failed(hr)) return hr;
        if (!request) return s_ok;
        describe(x);
        return s_ok;
    }
    void describe(Context& x) {
        const Scratch s(x, 0x1000);
        x.memory.write<Dword>(s, 0x7fc);
        if (Dword(x.system("wininet.dll", "InternetQueryOptionW", request, 34, s + 8, s))) // INTERNET_OPTION_URL
            items.set(stream_effective_url, Value::string(x.text(s + 8, true)));
        if (auto type = header(x, u"Content-Type")) items.set(stream_content_type, Value::string(type->substr(0, type->find(u';'))));
        x.memory.write<Dword>(s, 16);
        if (Dword(x.system("wininet.dll", "HttpQueryInfoW", request, 0x4000000b, s + 8, s, 0)) && // Last-Modified as a SYSTEMTIME
            Dword(x.kernel("SystemTimeToFileTime", s + 8, s + 24))) {
            const auto stamp = x.memory.read<std::array<Byte, 8>>(s + 24);
            items.set(stream_modified, Value::bytes({stamp.begin(), stamp.end()}));
        }
    }

    // ---- Data

    // Loads until `at` is here, or the file ends. Without a size, nobody
    // knows whether it ever does: keep only so much of what has passed.
    Dword load(Context& x, Va at) {
        constexpr Dword piece = 0x10000, near = 0x40000;
        constexpr Va window = 0x4000000;
        unsigned failures{};
        while (parts.here_until(at) == at && !(size && at >= *size)) {
            if (closed) return e_invalid_request;
            const bool behind = request && place > at, far = request && ranges && at - place > near;
            if (!request || behind || far) {
                if (!size && at < place && !ranges) return e_not_seekable;
                if (const auto hr = ask(x, ranges ? at : 0); failed(hr)) {
                    if (closed) return e_invalid_request;
                    if (++failures == 3 || (hr & 0xffff0000) != 0x80070000) return hr;
                    x.sleep(100 * failures);
                }
                continue;
            }
            const Scratch s(x, piece + 8);
            x.memory.write<Dword>(s, 0);
            // A live transmission may take long to fill a large piece.
            const auto wanted = size ? Dword(std::min<Va>(piece, *size - place)) : Dword(0x1000);
            const bool ok = !wanted || Dword(x.system("wininet.dll", "InternetReadFile", request, s + 8, wanted, s));
            const auto got = std::min(x.memory.read<Dword>(s), wanted);
            if (got) {
                std::vector<Byte> data(got);
                x.memory.read(s + 8, data.data(), got);
                if (::pwrite(file, data.data(), got, off_t(place)) != ssize_t(got)) return hresult(112);
                parts.add(place, place + got);
                place += got;
                failures = 0;
                if (!size && place > window && !(place & 0xfffff)) {
                    fpunchhole_t hole{0, 0, 0, off_t(place - window)};
                    ::fcntl(file, F_PUNCHHOLE, &hole);
                    parts.drop_before(place - window);
                }
                continue;
            }
            hang_up(x);
            if (ok && !size) return size = place, s_ok; // the end tells the size
            if (closed) return e_invalid_request;
            if (++failures == 3 || (!size && !ranges)) return e_network_read;
        }
        return s_ok;
    }
    Dword move(Context& x, bool write, Va at, Va data, Dword count, Dword& done) override {
        if (write) return e_access_denied;
        if (closed) return e_invalid_request;
        x.wait(turn, infinite);
        Dword hr = s_ok;
        std::vector<Byte> bytes;
        while (done < count) {
            const auto from = at + done;
            if (hr = load(x, from); failed(hr)) break;
            const auto ready = std::min<Va>(parts.here_until(from) - from, count - done);
            if (!ready) break;
            bytes.resize(std::min<Va>(ready, 0x100000));
            if (::pread(file, bytes.data(), bytes.size(), off_t(from)) != ssize_t(bytes.size())) { hr = e_network_read; break; }
            x.memory.write(data + done, bytes.data(), bytes.size());
            done += Dword(bytes.size());
        }
        x.set_event(turn);
        return done && !closed ? s_ok : hr; // the next read meets the error again
    }
    bool complete() const { return size && parts.here_until(0) >= *size; }
    Dword capabilities() const override {
        const Dword seek = size ? ranges ? can_seek : can_seek | slow_seek : 0;
        return can_read | (complete() ? can_seek | no_network : seek | partly_here);
    }
    Dword length(Context&, Va& out) override {
        if (!size) return e_unknown_length;
        out = *size;
        return s_ok;
    }
    Dword resize(Context&, Va) override { return e_access_denied; }
    // Whoever waits for the network gives up.
    void close(Context& x) override {
        closed = true;
        hang_up(x);
        if (const auto old = std::exchange(session, 0)) x.system("wininet.dll", "InternetCloseHandle", old);
    }
    void closing(Context& x) override {
        close(x);
        x.close(std::exchange(turn, 0));
    }

    // ---- IMFByteStreamCacheControl2 and IMFByteStreamTimeSeek

    Va StopBackgroundTransfer(Context&) { return s_ok; }
    Va GetByteRanges(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        const auto& list = parts.list();
        const auto out = x.task_alloc(16 * std::max<std::size_t>(1, list.size()));
        Va at = out;
        for (const auto& [start, end] : list) {
            x.memory.write(at, std::array<Va, 2>{start, end});
            at += 16;
        }
        x.put(1, Dword(list.size()));
        x.put(2, out);
        return s_ok;
    }
    Va IsBackgroundTransferActive(Context& x) { return x.put(1, Dword(0)) ? s_ok : e_pointer; }
    Va IsTimeSeekSupported(Context& x) { return x.put(1, Dword(0)) ? s_ok : e_pointer; }
};
constexpr Method cache_methods[] = {
    MEDIA_METHOD(HttpStream, StopBackgroundTransfer), MEDIA_METHOD(HttpStream, GetByteRanges), MEDIA_MISSING(SetCacheLimit),
    MEDIA_METHOD(HttpStream, IsBackgroundTransferActive),
};
constexpr Method time_seek_methods[] = {MEDIA_METHOD(HttpStream, IsTimeSeekSupported), MEDIA_MISSING(TimeSeek), MEDIA_MISSING(GetTimeSeekResult)};
constexpr Interface cache_base_type{"IMFByteStreamCacheControl", iid_cache_control, nullptr, std::span(cache_methods).first(1)};
constexpr Interface cache_type{"IMFByteStreamCacheControl2", iid_cache_control2, &cache_base_type, std::span(cache_methods).subspan(1)};
constexpr Interface time_seek_type{"IMFByteStreamTimeSeek", iid_time_seek, nullptr, time_seek_methods};
std::vector<const Interface*> HttpStream::interfaces() const { return {&byte_stream_type, &attributes_type, &cache_type, &time_seek_type}; }

struct Scheme { std::u16string_view name, real; };
constexpr Scheme web_schemes[]{{u"http", u"http"}, {u"https", u"https"}, {u"httpd", u"http"}, {u"httpsd", u"https"}, {u"mms", u"http"}};

} // namespace

bool is_web_scheme(std::u16string_view scheme) { return std::ranges::find(web_schemes, scheme, &Scheme::name) != std::end(web_schemes); }

Dword open_web_stream(Context& x, const std::u16string& url, Ptr& out) {
    const auto colon = url.find(u':');
    std::u16string scheme = url.substr(0, colon);
    for (auto& c : scheme) if (c >= u'A' && c <= u'Z') c += 32;
    const auto known = std::ranges::find(web_schemes, std::u16string_view(scheme), &Scheme::name);
    if (colon == url.npos || known == std::end(web_schemes)) return e_scheme;
    const auto s = x.core.make<HttpStream>();
    const auto held = Ptr::take(s->pointer(byte_stream_type));
    s->url = std::u16string(known->real) + url.substr(colon, url.find(u'#') - colon);
    if (const auto hr = s->open(x); failed(hr)) return hr == e_name_not_resolved && scheme == u"http" ? e_server_not_found : hr;
    out = Ptr::add(x, held.get());
    return s_ok;
}

} // namespace transmute::win64::media::mf
