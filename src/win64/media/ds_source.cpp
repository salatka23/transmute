#include "win64/media/ds_file.hpp"
#include "win64/media/guest_file.hpp"
#include "win64/media/registry.hpp"
#include "win64/runtime/media_types.hpp"

#include <algorithm>
#include <charconv>
#include <deque>

// The file source filter, which others read from at any position.
namespace transmute::win64::media::ds {
namespace {

// ---- What a file is ----------------------------------------------------

std::vector<Byte> hex(std::string_view text) {
    std::vector<Byte> out;
    for (std::size_t i = 0; i + 1 < text.size(); i += 2) {
        Byte b{};
        std::from_chars(text.data() + i, text.data() + i + 2, b, 16);
        out.push_back(b);
    }
    return out;
}

using Reader = std::function<std::vector<Byte>(std::int64_t, std::size_t)>;

// A pattern as the registry has it: offset, length, mask, value and more of the same.
bool fits(std::string_view pattern, std::int64_t size, const Reader& read) {
    std::vector<std::string_view> parts;
    for (std::size_t at = 0; at <= pattern.size();) {
        const auto end = std::min(pattern.find(',', at), pattern.size());
        auto part = pattern.substr(at, end - at);
        while (!part.empty() && part.front() == ' ') part.remove_prefix(1);
        while (!part.empty() && part.back() == ' ') part.remove_suffix(1);
        parts.push_back(part);
        at = end + 1;
    }
    if (parts.size() < 4) return false;
    for (std::size_t i = 0; i + 3 < parts.size(); i += 4) {
        std::int64_t at{};
        std::size_t length{};
        std::from_chars(parts[i].data(), parts[i].data() + parts[i].size(), at);
        std::from_chars(parts[i + 1].data(), parts[i + 1].data() + parts[i + 1].size(), length);
        if (at < 0) at += size;
        const auto mask = hex(parts[i + 2]), value = hex(parts[i + 3]);
        if (at < 0 || !length || length > 0x1000 || value.size() < length) return false;
        const auto found = read(at, length);
        if (found.size() < length) return false;
        for (std::size_t b = 0; b < length; ++b)
            if ((found[b] ^ value[b]) & (b < mask.size() ? mask[b] : 0xff)) return false;
    }
    return true;
}

std::string narrow(const std::u16string& s) {
    std::string out;
    for (const auto c : s) out.push_back(c < 0x80 ? char(c) : '?');
    return out;
}

bool same_extension(std::u16string_view a, std::u16string_view b) {
    return std::ranges::equal(a, b, {}, [](char16_t c) { return c >= u'A' && c <= u'Z' ? char16_t(c + 32) : c; });
}

FileKind identify(Context& x, const std::u16string& path, std::int64_t size, const Reader& read) {
    FileKind kind;
    const auto types = RegistryKey::open(x, RegistryKey::classes, u"Media Type");
    // The extension decides, then what the registry knows, then what a new
    // registry would.
    if (const auto dot = path.find_last_of(u"./\\"); dot != path.npos && path[dot] == u'.') {
        const auto e = types ? types.open(u"Extensions\\" + path.substr(dot)) : RegistryKey();
        if (const auto source = e ? e.text(u"Source Filter") : std::nullopt) {
            kind.source = parse_guid(*source);
            if (const auto t = e.text(u"Media Type")) kind.major = parse_guid(*t).value_or(kind.major);
            if (const auto t = e.text(u"Subtype")) kind.sub = parse_guid(*t).value_or(null_guid);
            if (kind.source) return kind;
        }
        if (same_extension(path.substr(dot), u".mp3")) return kind.sub = stream_mpeg1_audio, kind;
    }
    if (types) for (const auto& major : types.keys()) {
        const auto id = parse_guid(major);
        if (!id) continue;
        const auto key = types.open(major);
        for (const auto& sub : key.keys()) {
            const auto s = parse_guid(sub);
            const auto k = s ? key.open(sub) : RegistryKey();
            if (!k) continue;
            for (unsigned i = 0; i < 100; ++i) {
                const auto n = std::to_string(i);
                const auto pattern = k.text(std::u16string(n.begin(), n.end()));
                if (!pattern) break;
                if (!fits(narrow(*pattern), size, read)) continue;
                kind.major = *id, kind.sub = *s;
                if (const auto source = k.text(u"Source Filter")) kind.source = parse_guid(*source);
                return kind;
            }
        }
    }
    for (const auto& p : media_type_patterns) if (fits(p.pattern, size, read)) return kind.sub = *parse_guid(p.sub), kind;
    return kind;
}

// ---- The filter --------------------------------------------------------

extern const Interface reader_type, file_source_type;

struct FileFilter;
struct ReaderPin : OutputPin {
    std::shared_ptr<GuestFile> file;
    Format own;
    std::int64_t size{};
    std::deque<std::pair<Va, Va>> done; // samples and what the caller knows them by
    bool flushing{};
    Va arrived{};

    std::vector<const Interface*> interfaces() const override { return {&pin_type, &reader_type, &quality_type}; }
    Dword accept(Context&, const Format& f) override { return f.major == own.major && (f.sub != null_guid || own.sub == null_guid) ? s_ok : s_false; }
    std::vector<Format> formats(Context&) override {
        Format any;
        any.major = major_stream;
        return {own, any};
    }
    // The peer reads when it wants to; nothing is sent to it.
    Dword joined(Context&) override { return s_ok; }
    Dword activate(Context&) override { return s_ok; }
    void deactivate(Context&) override {}
    void buffers(Properties&) override {}
    void closing(Context& x) override { x.close(std::exchange(arrived, 0)); }

    Va RequestAllocator(Context& x) {
        if (!x.arg(2) || !x.arg(3)) return e_pointer;
        auto wanted = x.memory.read<Properties>(x.arg(2));
        if (wanted.align <= 0) wanted.align = 1;
        Scratch cell(x, 32);
        x.memory.write(cell, wanted);
        const auto use = [&](Va a) {
            if (failed(Dword(x.invoke(a, 3, cell, cell + 16)))) return false;
            x.memory.write(x.arg(2), x.memory.read<Properties>(cell + 16));
            x.memory.write(x.arg(3), a);
            return true;
        };
        if (x.arg(1) && use(x.arg(1))) return x.add_ref(x.arg(1)), s_ok;
        auto own_one = Ptr::take(make_allocator(x)->pointer(allocator_type));
        if (!use(own_one.get())) return e_fail;
        own_one.detach();
        return s_ok;
    }
    // Reads the part of the file that the times of a sample say, one second for a byte.
    Dword fill(Context& x, Va sample) {
        const auto info = read_sample(x, sample);
        if (!info.start || !info.stop) return e_no_sample_time;
        const auto from = *info.start / second, to = *info.stop / second;
        if (from < 0 || to < from) return e_invalid_arg;
        const auto room = Dword(x.invoke(sample, 4));
        const auto count = std::size_t(std::min<std::int64_t>(to - from, room));
        const auto data = from >= size ? std::vector<Byte>() : file->bytes(x, Va(from), count);
        x.memory.write(info.data, data.data(), data.size());
        x.invoke(sample, 12, data.size());
        return data.size() < count && !data.empty() ? s_false : s_ok;
    }
    Va Request(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (flushing) return e_wrong_state;
        const auto info = read_sample(x, x.arg(1));
        if (!info.start) return e_no_sample_time;
        if (*info.start / second >= size) return hresult(38); // ERROR_HANDLE_EOF
        if (const auto hr = fill(x, x.arg(1)); failed(hr)) return hr;
        done.emplace_back(x.arg(1), x.arg(2));
        if (arrived) x.set_event(arrived);
        return s_ok;
    }
    Va WaitForNext(Context& x) {
        if (!x.arg(2) || !x.arg(3)) return e_pointer;
        x.put(2, Va{});
        x.put(3, Va{});
        const auto timeout = x.u32(1), begin = now_ms();
        for (;;) {
            if (!done.empty()) {
                x.put(2, done.front().first);
                x.put(3, done.front().second);
                done.pop_front();
                return s_ok;
            }
            if (flushing) return e_wrong_state;
            const auto passed = now_ms() - begin;
            if (timeout != infinite && passed >= timeout) return e_timeout;
            if (!arrived) {
                arrived = x.make_event(false);
                continue;
            }
            x.wait(arrived, timeout == infinite ? infinite : timeout - passed);
        }
    }
    Va SyncReadAligned(Context& x) { return x.arg(1) ? fill(x, x.arg(1)) : e_pointer; }
    Va SyncRead(Context& x) {
        if (!x.arg(3)) return e_pointer;
        const auto at = std::int64_t(x.arg(1));
        const auto count = x.i32(2);
        if (at < 0 || count < 0) return e_invalid_arg;
        if (at >= size) return s_false;
        const auto data = file->bytes(x, Va(at), std::size_t(count));
        x.memory.write(x.arg(3), data.data(), data.size());
        return data.size() < std::size_t(count) ? s_false : s_ok;
    }
    Va Length(Context& x) {
        x.put(1, size);
        x.put(2, size);
        return s_ok;
    }
    Va AsyncBeginFlush(Context& x) {
        flushing = true;
        if (arrived) x.set_event(arrived);
        return s_ok;
    }
    Va AsyncEndFlush(Context&) { return flushing = false, s_ok; }
};

struct FileFilter : Filter {
    std::u16string path;
    ReaderPin* pin{};
    FileFilter() { class_id = class_async_reader; }
    std::vector<const Interface*> interfaces() const override { return {&filter_type, &file_source_type}; }

    Va Load(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (pin) return e_fail;
        const auto wanted = x.text(x.arg(1), true);
        auto file = std::make_shared<GuestFile>();
        if (!file->open(x, wanted, GuestFile::read, 5, GuestFile::open_existing)) return hresult(file->error());
        const auto size = std::int64_t(file->size(x));
        Format f;
        f.major = major_stream;
        if (x.arg(2)) f = Format::read(x.memory, x.arg(2));
        else f.sub = identify(x, wanted, size, [&](std::int64_t at, std::size_t n) { return file->bytes(x, Va(at), n); }).sub;
        if (pin) return file->close(x), e_fail;
        const auto made = add_pin<ReaderPin>(x);
        made->file = std::move(file);
        made->size = size;
        made->own = std::move(f);
        pin = made.get();
        path = wanted;
        return s_ok;
    }
    Va GetCurFile(Context& x) {
        if (!x.arg(1)) return e_pointer;
        x.put(1, pin ? x.task_string(path) : Va{});
        if (!x.arg(2)) return s_ok;
        if (pin) pin->own.write(x, x.arg(2));
        else x.memory.write(x.arg(2), std::array<Byte, Format::bytes>{});
        return s_ok;
    }
    void closing(Context& x) override {
        if (pin) {
            pin->file->close(x);
            pin->closing(x);
        }
        Filter::closing(x);
    }
};

constexpr Method reader_methods[] = {MEDIA_METHOD(ReaderPin, RequestAllocator), MEDIA_METHOD(ReaderPin, Request), MEDIA_METHOD(ReaderPin, WaitForNext),
                                     MEDIA_METHOD(ReaderPin, SyncReadAligned), MEDIA_METHOD(ReaderPin, SyncRead), MEDIA_METHOD(ReaderPin, Length),
                                     {"BeginFlush", bound<ReaderPin, &ReaderPin::AsyncBeginFlush>}, {"EndFlush", bound<ReaderPin, &ReaderPin::AsyncEndFlush>}};
constexpr Interface reader_type{"IAsyncReader", iid_async_reader, nullptr, reader_methods};
constexpr Method file_source_methods[] = {MEDIA_METHOD(FileFilter, Load), MEDIA_METHOD(FileFilter, GetCurFile)};
constexpr Interface file_source_type{"IFileSourceFilter", iid_file_source, nullptr, file_source_methods};

} // namespace

std::optional<FileKind> file_kind(Context& x, const std::u16string& path, Dword& hr) {
    GuestFile file;
    hr = s_ok;
    if (!file.open(x, path, GuestFile::read, 5, GuestFile::open_existing)) return hr = hresult(file.error()), std::nullopt;
    const auto size = std::int64_t(file.size(x));
    auto kind = identify(x, path, size, [&](std::int64_t at, std::size_t n) { return file.bytes(x, Va(at), n); });
    file.close(x);
    return kind;
}

std::span<const Class> ds_source_classes() {
    static constexpr Class classes[] = {{class_async_reader, [](Context& x) -> std::shared_ptr<Object> { return x.core.make<FileFilter>(); }}};
    return classes;
}

} // namespace transmute::win64::media::ds
