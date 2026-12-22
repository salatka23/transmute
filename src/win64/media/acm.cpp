#include "win64/media/audio_codec.hpp"
#include "win64/media/dialog.hpp"

#include <algorithm>

// The Audio Compression Manager, msacm32. Its structures are byte packed.
namespace transmute::win64::media {
namespace {

constexpr Dword invalid_handle = 5, no_driver = 6, not_supported = 8, invalid_flag = 10, invalid_param = 11, not_possible = 512,
                busy = 513, unprepared = 514, canceled = 515;
constexpr Dword support_codec = 1, support_converter = 2, support_filter = 4, support_hardware = 8,
                support_local = 0x40000000, support_disabled = 0x80000000;

// ACMDM_ messages to installable drivers
constexpr Dword dm_details = 0x600a, dm_tag_details = 0x6019, dm_format_details = 0x601a, dm_suggest = 0x601b,
                dm_open = 0x604c, dm_close = 0x604d, dm_size = 0x604e, dm_convert = 0x604f, dm_reset = 0x6050, dm_prepare = 0x6051,
                dm_unprepare = 0x6052;

#pragma pack(push, 1)
template<class Char> struct DriverDetails { // ACMDRIVERDETAILS
    Dword size, type, compressor;
    Word maker, product;
    Dword manager, version, support, tags, filters;
    Va icon;
    Char name[32], description[128], copyright[80], licensing[128], features[512];
};
template<class Char> struct TagDetails { // ACMFORMATTAGDETAILS
    Dword size, index, tag, format_size, support, formats;
    Char name[48];
};
template<class Char> struct FormatDetails { // ACMFORMATDETAILS
    Dword size, index, tag, support;
    Va format;
    Dword format_size;
    Char name[128];
};
struct Suggest { Dword size, flags; Va from; Dword from_size; Va to; Dword to_size; };
struct StreamInstance { Dword size; Va from, to, filter, callback, instance; Dword flags, driver_flags; Va driver, stream; };
struct StreamSize { Dword size, flags, source, target; };
struct Header { // ACMSTREAMHEADER, up to the driver's part
    Dword size, status;
    Va user, source;
    Dword source_length, source_used;
    Va source_user, target;
    Dword target_length, target_used;
    Va target_user;
};
struct Choose { // ACMFORMATCHOOSE, up to the names
    Dword size, style;
    Va owner, format;
    Dword format_size;
    Va title;
};
struct ChooseTail { Va name; Dword name_size, enumerate; Va enumerate_format, instance, template_name, data, hook; };
#pragma pack(pop)
static_assert(sizeof(DriverDetails<char>) == 924 && sizeof(TagDetails<char>) == 72 && sizeof(FormatDetails<char>) == 156);
static_assert(sizeof(Header) == 64 && sizeof(Suggest) == 32 && sizeof(StreamInstance) == 68);

struct Driver {
    Va id{};
    const AudioCodec* codec{};
    Va function{}, instance{}, module{}; // installed by the program
    Dword support{};
    Dword tags{};
    bool disabled{};
};
struct Stream {
    std::shared_ptr<Driver> driver;
    Wave from, to;
    std::unique_ptr<AudioStream> codec;
    std::shared_ptr<Scratch> instance; // for an installed driver
};
struct Manager : State {
    std::vector<std::shared_ptr<Driver>> drivers;
    std::map<Va, std::shared_ptr<Driver>> open;
    std::map<Va, std::shared_ptr<Stream>> streams;
    Va next{0x4143'0010};

    Manager() {
        for (const auto& c : audio_codecs()) {
            auto d = std::make_shared<Driver>();
            d->id = next += 16;
            d->codec = &c;
            d->support = c.support;
            d->tags = Dword(c.tags.size());
            drivers.push_back(std::move(d));
        }
    }
    std::shared_ptr<Driver> by_id(Va id) const {
        for (const auto& d : drivers) if (d->id == id) return d;
        return nullptr;
    }
    std::shared_ptr<Driver> by_handle(Va handle) const {
        const auto it = open.find(handle);
        return it == open.end() ? nullptr : it->second;
    }
    std::shared_ptr<Stream> stream(Va handle) const {
        const auto it = streams.find(handle);
        return it == streams.end() ? nullptr : it->second;
    }
};
Manager& manager(Context& x) { return x.core.state<Manager>(); }

Dword message(Context& x, const Driver& d, Dword code, Va first = 0, Va second = 0) {
    return Dword(x.guest(d.function, {d.instance, d.id, code, first, second}));
}

// The enabled drivers, or only the open one a program named.
std::optional<std::vector<std::shared_ptr<Driver>>> candidates(Context& x, Va handle) {
    auto& m = manager(x);
    if (handle) {
        if (auto d = m.by_handle(handle)) return std::vector{std::move(d)};
        return {};
    }
    std::vector<std::shared_ptr<Driver>> all;
    for (const auto& d : m.drivers) if (!d->disabled) all.push_back(d);
    return all;
}

// ---- What drivers can do -----------------------------------------------

struct Tag { Dword index{}, tag{}, size{}, support{}, formats{}; std::u16string name; };

std::vector<Tag> tags(Context& x, const Driver& d) {
    std::vector<Tag> all;
    if (d.codec) {
        for (const auto& t : d.codec->tags)
            all.push_back({Dword(all.size()), t.tag, t.size, d.support, Dword(d.codec->formats(t.tag).size()), std::u16string(t.name)});
        return all;
    }
    Scratch memory(x, sizeof(TagDetails<char16_t>));
    for (Dword i = 0; i < std::min(d.tags, 256u); ++i) {
        TagDetails<char16_t> t{};
        t.size = sizeof(t);
        t.index = i;
        x.memory.write(memory, t);
        if (message(x, d, dm_tag_details, memory, 0)) continue;
        t = x.memory.read<TagDetails<char16_t>>(memory);
        t.name[47] = 0;
        if (t.tag) all.push_back({i, t.tag, t.format_size, t.support, t.formats, t.name});
    }
    return all;
}
std::optional<Tag> find_tag(Context& x, const Driver& d, Dword tag) {
    for (auto& t : tags(x, d)) if (t.tag == tag) return std::move(t);
    return {};
}
Dword largest(Context& x, const Driver& d) {
    Dword size = 0;
    for (const auto& t : tags(x, d)) size = std::max(size, t.size);
    return size;
}

struct Format { Wave wave; std::u16string name; Dword support{}; };

// Format number `index` of a tag.
std::optional<Format> standard_format(Context& x, const Driver& d, const Tag& tag, Dword index) {
    if (index >= tag.formats) return {};
    if (d.codec) {
        const auto all = d.codec->formats(Word(tag.tag));
        return Format{all[index], format_text(all[index]), d.support};
    }
    Scratch memory(x, sizeof(FormatDetails<char16_t>) + tag.size + 18);
    FormatDetails<char16_t> f{};
    f.size = sizeof(f);
    f.index = index;
    f.tag = tag.tag;
    f.format = memory + sizeof(f);
    f.format_size = tag.size + 18;
    x.memory.write(memory, f);
    x.memory.write(f.format, Word(tag.tag));
    if (message(x, d, dm_format_details, memory, 0)) return {};
    f = x.memory.read<FormatDetails<char16_t>>(memory);
    f.name[127] = 0;
    auto wave = Wave::read(x.memory, memory + sizeof(f));
    return Format{wave, f.name[0] ? std::u16string(f.name) : format_text(wave), f.support};
}

// Writes a format, of which the guest has room for `size` bytes.
void put_format(Context& x, Va address, const Wave& wave, std::size_t size) {
    const auto bytes = wave.bytes();
    x.memory.write(address, bytes.data(), std::min(bytes.size(), size));
}

// ---- Drivers -----------------------------------------------------------

Va acmGetVersion(Context&) { return 0x05000000; }

Va acmMetrics(Context& x) {
    auto& m = manager(x);
    const auto object = x.arg(0);
    const auto metric = x.u32(1);
    std::shared_ptr<Driver> driver;
    if (object) {
        driver = m.by_id(object);
        if (!driver) driver = m.by_handle(object);
        if (!driver)
            if (const auto s = m.stream(object)) driver = s->driver;
        if (!driver || metric < 50) return invalid_handle;
    }
    const auto count = [&](Dword support, bool local, bool disabled) {
        return Dword(std::ranges::count_if(m.drivers, [&](const auto& d) {
            return (!support || d->support & support) && (!local || d->support & support_local) && d->disabled == disabled;
        }));
    };
    Dword value = 0;
    switch (metric) {
    case 1: value = count(0, false, false); break;
    case 2: value = count(support_codec, false, false); break;
    case 3: value = count(support_converter, false, false); break;
    case 4: value = count(support_filter, false, false); break;
    case 5: value = count(0, false, true); break;
    case 6: value = count(support_hardware, false, false); break;
    case 20: value = count(0, true, false); break;
    case 21: value = count(support_codec, true, false); break;
    case 22: value = count(support_converter, true, false); break;
    case 23: value = count(support_filter, true, false); break;
    case 24: value = count(0, true, true); break;
    case 30: case 31: return not_supported; // no conversion in hardware
    case 50:
        if (driver) value = largest(x, *driver);
        else for (const auto& d : std::vector(m.drivers)) if (!d->disabled) value = std::max(value, largest(x, *d));
        break;
    case 51: value = 0; break;
    case 100:
        if (!driver) return invalid_handle;
        value = driver->support | (driver->disabled ? support_disabled : 0);
        break;
    case 101:
        if (!driver) return invalid_handle;
        value = Dword(std::ranges::find(m.drivers, driver) - m.drivers.begin()) + 1;
        break;
    default: return not_supported;
    }
    return x.put(2, value) ? 0 : invalid_param;
}

Va acmDriverEnum(Context& x) {
    const auto callback = x.arg(0), instance = x.arg(1);
    const auto flags = x.u32(2);
    if (!callback) return invalid_param;
    if (flags & ~(support_local | support_disabled)) return invalid_flag;
    for (const auto& d : std::vector(manager(x).drivers)) {
        if (d->disabled && !(flags & support_disabled)) continue;
        if (d->support & support_local && flags & support_local) continue;
        if (!Dword(x.guest(callback, {d->id, instance, d->support | (d->disabled ? support_disabled : 0)}))) break;
    }
    return 0;
}

Va acmDriverID(Context& x) {
    auto& m = manager(x);
    auto driver = m.by_handle(x.arg(0));
    if (!driver)
        if (const auto s = m.stream(x.arg(0))) driver = s->driver;
    if (!driver) return invalid_handle;
    if (!x.arg(1)) return invalid_param;
    if (x.u32(2)) return invalid_flag;
    x.put(1, driver->id);
    return 0;
}

Va acmDriverOpen(Context& x) {
    auto& m = manager(x);
    if (!x.arg(0)) return invalid_param;
    const auto driver = m.by_id(x.arg(1));
    if (!driver) return invalid_handle;
    if (x.u32(2)) return invalid_flag;
    const auto handle = m.next += 16;
    m.open[handle] = driver;
    x.put(0, handle);
    return 0;
}
Va acmDriverClose(Context& x) {
    auto& open = manager(x).open;
    const auto it = open.find(x.arg(0));
    if (it == open.end()) return invalid_handle;
    if (x.u32(1)) return invalid_flag;
    open.erase(it);
    return 0;
}

template<class Char> void fill(Char* out, std::size_t size, std::u16string_view text) {
    for (std::size_t i = 0; i < std::min(size - 1, text.size()); ++i) out[i] = Char(text[i]);
}

template<class Char> Va driver_details(Context& x) {
    const auto id = x.arg(0), out = x.arg(1);
    if (!out) return invalid_param;
    const auto size = x.memory.read<Dword>(out);
    if (size < 4) return invalid_param;
    const auto driver = manager(x).by_id(id);
    if (!driver) return invalid_handle;
    if (x.u32(2)) return invalid_flag;
    DriverDetails<char16_t> d{};
    d.size = sizeof(d);
    if (driver->codec) {
        const auto& c = *driver->codec;
        d.type = fourcc('a', 'u', 'd', 'c');
        d.maker = c.maker;
        d.product = c.product;
        d.manager = 0x03320000;
        d.version = 0x04000000;
        d.support = c.support;
        d.tags = Dword(c.tags.size());
        fill(d.name, 32, c.name);
        fill(d.description, 128, c.description);
        fill(d.features, 512, u"Converts audio in software.");
    } else {
        Scratch memory(x, sizeof(d));
        x.memory.write(memory, d);
        if (const auto error = message(x, *driver, dm_details, memory)) return error;
        d = x.memory.read<DriverDetails<char16_t>>(memory);
    }
    d.support |= driver->support & support_local;
    if (driver->disabled) d.support |= support_disabled;
    DriverDetails<Char> result{};
    std::memcpy(&result, &d, offsetof(DriverDetails<Char>, name));
    fill(result.name, 32, std::u16string_view(d.name, 32));
    fill(result.description, 128, std::u16string_view(d.description, 128));
    fill(result.copyright, 80, std::u16string_view(d.copyright, 80));
    fill(result.licensing, 128, std::u16string_view(d.licensing, 128));
    fill(result.features, 512, std::u16string_view(d.features, 512));
    result.size = std::min<Dword>(size, sizeof(result));
    x.memory.write(out, &result, result.size);
    return 0;
}

void unload(Context& x, const Driver& d, bool opened) {
    if (opened) message(x, d, 4); // DRV_CLOSE
    message(x, d, 5);             // DRV_DISABLE
    message(x, d, 6);             // DRV_FREE
    if (d.module) x.kernel("FreeLibrary", d.module);
}

template<bool Wide> Va driver_add(Context& x) {
    const auto flags = x.u32(4), kind = flags & 7;
    if (!x.arg(0)) return invalid_param;
    if (flags & ~0xfu) return invalid_flag;
    auto d = std::make_shared<Driver>();
    if (kind == 3) { // ACM_DRIVERADDF_FUNCTION
        d->function = x.arg(2);
    } else if (kind == 1) { // NAME, of a driver DLL
        d->module = x.kernel(Wide ? Name("LoadLibraryW") : Name("LoadLibraryA"), x.arg(2));
        Scratch text(x, 16);
        x.memory.write(text, "DriverProc", 11);
        if (d->module) d->function = x.kernel("GetProcAddress", d->module, Va(text));
    } else if (kind == 4) {
        return not_supported; // windows are told of changes, of which there are none
    } else {
        return invalid_flag;
    }
    if (!d->function) return kind == 3 ? invalid_param : no_driver;
    auto& m = manager(x);
    d->id = m.next += 16;
    if (!message(x, *d, 1)) return no_driver; // DRV_LOAD
    message(x, *d, 2);                        // DRV_ENABLE
#pragma pack(push, 1)
    struct { Dword size, type, compressor, version, flags, error; Va section, alias; Dword node; } open{
        44, fourcc('a', 'u', 'd', 'c'), 0, 0x05000000, 0, 0, 0, 0, 0};
#pragma pack(pop)
    static_assert(sizeof(open) == 44);
    Scratch memory(x, sizeof(DriverDetails<char16_t>));
    x.memory.write(memory, &open, sizeof(open));
    d->instance = x.guest(d->function, {0, d->id, 3, 0, Va(memory)}); // DRV_OPEN
    if (!d->instance) {
        unload(x, *d, false);
        return no_driver;
    }
    DriverDetails<char16_t> details{};
    details.size = sizeof(details);
    x.memory.write(memory, details);
    if (message(x, *d, dm_details, memory)) {
        unload(x, *d, true);
        return no_driver;
    }
    details = x.memory.read<DriverDetails<char16_t>>(memory);
    d->support = details.support | support_local;
    d->tags = details.tags;
    m.drivers.push_back(d);
    x.put(0, d->id);
    return 0;
}

Va acmDriverRemove(Context& x) {
    auto& m = manager(x);
    const auto driver = m.by_id(x.arg(0));
    if (!driver) return invalid_handle;
    if (x.u32(1)) return invalid_flag;
    if (driver->codec) return not_supported;
    for (const auto& [handle, d] : m.open) if (d == driver) return busy;
    for (const auto& [handle, s] : m.streams) if (s->driver == driver) return busy;
    std::erase(m.drivers, driver);
    unload(x, *driver, true);
    return 0;
}

Va acmDriverPriority(Context& x) {
    auto& m = manager(x);
    const auto flags = x.u32(2), priority = x.u32(1);
    if (flags & ~0x30003u || (flags & 3) == 3) return invalid_flag;
    if (flags & 0x30000) return x.arg(0) ? invalid_param : 0; // begin or end a series of changes
    const auto driver = m.by_id(x.arg(0));
    if (!driver) return invalid_handle;
    if (flags & 1) driver->disabled = false;
    if (flags & 2) driver->disabled = true;
    if (priority) {
        std::erase(m.drivers, driver);
        const auto at = priority == 0xffffffff ? m.drivers.size() : std::min<std::size_t>(priority - 1, m.drivers.size());
        m.drivers.insert(m.drivers.begin() + long(at), driver);
    }
    return 0;
}

Va acmDriverMessage(Context& x) {
    auto& m = manager(x);
    auto driver = m.by_handle(x.arg(0));
    if (!driver) driver = m.by_id(x.arg(0));
    if (!driver) return invalid_handle;
    return driver->codec ? not_supported : message(x, *driver, x.u32(1), x.arg(2), x.arg(3));
}

// ---- Format tags and formats -------------------------------------------

template<class Char> void put_tag(Context& x, Va out, const Tag& t) {
    TagDetails<Char> d{Dword(sizeof(d)), t.index, t.tag, t.size, t.support, t.formats, {}};
    fill(d.name, 48, t.name);
    x.memory.write(out, d);
}

template<class Char> Va tag_details(Context& x) {
    const auto out = x.arg(1);
    const auto flags = x.u32(2);
    if (!out || x.memory.read<Dword>(out) < sizeof(TagDetails<Char>)) return invalid_param;
    const auto in = x.memory.read<TagDetails<Char>>(out);
    if (in.support) return invalid_param;
    const auto drivers = candidates(x, x.arg(0));
    if (!drivers) return invalid_handle;
    std::optional<Tag> found;
    switch (flags) {
    case 0: // ACM_FORMATTAGDETAILSF_INDEX
        if (!x.arg(0)) return invalid_handle;
        for (auto& t : tags(x, *drivers->front())) if (t.index == in.index) found = std::move(t);
        if (!found) return invalid_param;
        break;
    case 1: // FORMATTAG
        if (!in.tag) return invalid_param;
        for (const auto& d : *drivers) if ((found = find_tag(x, *d, in.tag))) break;
        break;
    case 2: // LARGESTSIZE
        for (const auto& d : *drivers)
            for (auto& t : tags(x, *d))
                if ((!in.tag || t.tag == in.tag) && (!found || t.size > found->size)) found = std::move(t);
        break;
    default: return invalid_flag;
    }
    if (!found) return not_possible;
    put_tag<Char>(x, out, *found);
    return 0;
}

template<class Char> Va tag_enum(Context& x) {
    const auto out = x.arg(1), callback = x.arg(2), instance = x.arg(3);
    if (!out || x.memory.read<Dword>(out) < sizeof(TagDetails<Char>)) return invalid_param;
    if (!callback) return invalid_param;
    if (x.u32(4)) return invalid_flag;
    const auto drivers = candidates(x, x.arg(0));
    if (!drivers) return invalid_handle;
    for (const auto& d : *drivers) {
        for (const auto& t : tags(x, *d)) {
            // Without a driver, PCM is reported once, by its converter.
            if (!x.arg(0) && t.tag == tag_pcm && !(d->support & support_converter)) continue;
            put_tag<Char>(x, out, t);
            if (!Dword(x.guest(callback, {d->id, out, instance, d->support}))) return 0;
        }
    }
    return 0;
}

template<class Char> void put_details(Context& x, Va out, Dword index, const Format& f) {
    auto d = x.memory.read<FormatDetails<Char>>(out);
    d.index = index;
    d.tag = f.wave.tag;
    d.support = f.support;
    std::fill(std::begin(d.name), std::end(d.name), Char{});
    fill(d.name, 128, f.name);
    x.memory.write(out, d);
}

template<class Char> Va format_details(Context& x) {
    const auto out = x.arg(1);
    const auto flags = x.u32(2);
    if (!out || x.memory.read<Dword>(out) < sizeof(FormatDetails<Char>)) return invalid_param;
    const auto in = x.memory.read<FormatDetails<Char>>(out);
    if (!in.format || in.format_size < 16 || in.support) return invalid_param;
    if (flags > 1) return invalid_flag;
    const auto drivers = candidates(x, x.arg(0));
    if (!drivers) return invalid_handle;
    if (flags == 1) { // ACM_FORMATDETAILSF_FORMAT
        const auto wave = Wave::read(x.memory, in.format);
        if (!wave.tag || (in.tag && in.tag != wave.tag)) return invalid_param;
        for (const auto& d : *drivers) {
            if (d->codec) {
                if (!d->codec->find(wave.tag) || !d->codec->valid(wave)) continue;
                put_details<Char>(x, out, in.index, {wave, format_text(wave), d->support});
                return 0;
            }
            Scratch memory(x, sizeof(FormatDetails<char16_t>));
            FormatDetails<char16_t> f{};
            f.size = sizeof(f);
            f.tag = wave.tag;
            f.format = in.format;
            f.format_size = in.format_size;
            x.memory.write(memory, f);
            if (message(x, *d, dm_format_details, memory, 1)) continue;
            f = x.memory.read<FormatDetails<char16_t>>(memory);
            f.name[127] = 0;
            put_details<Char>(x, out, in.index, {wave, f.name[0] ? std::u16string(f.name) : format_text(wave), f.support});
            return 0;
        }
        return not_possible;
    }
    if (!in.tag) return invalid_param;
    for (const auto& d : *drivers) {
        const auto tag = find_tag(x, *d, in.tag);
        if (!tag) continue;
        const auto f = standard_format(x, *d, *tag, in.index);
        if (!f) return invalid_param;
        put_details<Char>(x, out, in.index, *f);
        // The fixed part is stored whether or not its size was given.
        put_format(x, in.format, f->wave, std::max<std::size_t>(in.format_size, in.tag == tag_pcm ? 16 : 18));
        return 0;
    }
    return invalid_param;
}

constexpr Dword match_tag = 0x10000, match_channels = 0x20000, match_rate = 0x40000, match_bits = 0x80000;

// Whether `d` converts between two formats.
Dword query_stream(Context& x, const Driver& d, const Wave& from, const Wave& to);

std::optional<Wave> suggest(Context& x, const Driver& d, const Wave& from, const Wave& wanted, Dword flags, std::size_t room) {
    std::optional<Wave> to;
    if (d.codec) {
        to = d.codec->suggest(from, flags & match_tag ? wanted.tag : Word(0));
        if (!to) return {};
        if (flags & (match_channels | match_rate | match_bits)) {
            // Another shape of the same kind, if the codec can make it.
            const bool same = (!(flags & match_channels) || wanted.channels == to->channels) &&
                              (!(flags & match_rate) || wanted.rate == to->rate) && (!(flags & match_bits) || wanted.bits == to->bits);
            if (!same) {
                std::optional<Wave> other;
                for (const auto& f : d.codec->formats(to->tag)) {
                    if ((flags & match_channels ? wanted.channels : to->channels) != f.channels) continue;
                    if ((flags & match_rate ? wanted.rate : to->rate) != f.rate) continue;
                    if ((flags & match_bits ? wanted.bits : to->bits) != f.bits) continue;
                    if (!query_stream(x, d, from, f)) { other = f; break; }
                }
                return other;
            }
        }
        return to;
    }
    const auto a = from.bytes();
    Scratch memory(x, sizeof(Suggest) + a.size() + room + 18);
    const auto b = wanted.bytes();
    Suggest s{Dword(sizeof(s)), flags, memory + sizeof(s), Dword(a.size()), memory + sizeof(s) + a.size(), Dword(room)};
    x.memory.write(memory, s);
    x.memory.write(s.from, a.data(), a.size());
    x.memory.write(s.to, b.data(), std::min(b.size(), room));
    if (message(x, d, dm_suggest, memory)) return {};
    return Wave::read(x.memory, s.to);
}

Va acmFormatSuggest(Context& x) {
    const auto flags = x.u32(4), size = x.u32(3);
    if (!x.arg(1) || !x.arg(2)) return invalid_param;
    if (flags & ~(match_tag | match_channels | match_rate | match_bits)) return invalid_flag;
    const auto from = Wave::read(x.memory, x.arg(1));
    const auto drivers = candidates(x, x.arg(0));
    if (!drivers) return invalid_handle;
    Wave wanted;
    if (flags & match_tag) wanted.tag = x.memory.read<Word>(x.arg(2));
    if (flags & match_channels) wanted.channels = x.memory.read<Word>(x.arg(2) + 2);
    if (flags & match_rate) wanted.rate = x.memory.read<Dword>(x.arg(2) + 4);
    if (flags & match_bits) wanted.bits = x.memory.read<Word>(x.arg(2) + 14);
    bool small = false, known = false;
    if (flags & match_tag) {
        Dword needed = 0;
        bool exists = false;
        for (const auto& d : *drivers)
            if (const auto t = find_tag(x, *d, wanted.tag)) { needed = std::max(needed, t->size); exists = true; }
        if (!exists) return not_possible;
        if (size < needed) return invalid_param;
    }
    for (const auto& d : *drivers) {
        if (!(flags & match_tag) && size < largest(x, *d)) { small = true; continue; }
        if (!find_tag(x, *d, from.tag) || (flags & match_tag && !find_tag(x, *d, wanted.tag))) continue;
        known = true;
        const auto to = suggest(x, *d, from, wanted, flags, size);
        if (!to) continue;
        put_format(x, x.arg(2), *to, size);
        return 0;
    }
    return small ? invalid_param : known || x.arg(0) ? not_possible : no_driver;
}

template<class Char> Va format_enum(Context& x) {
    const auto out = x.arg(1), callback = x.arg(2), instance = x.arg(3);
    const auto flags = x.u32(4);
    if (!out || x.memory.read<Dword>(out) < sizeof(FormatDetails<Char>)) return invalid_param;
    const auto in = x.memory.read<FormatDetails<Char>>(out);
    if (!callback || !in.format || in.support || in.format_size < 16) return invalid_param;
    if (flags & ~0x1ff0000u) return invalid_flag;
    const auto drivers = candidates(x, x.arg(0));
    if (!drivers) return invalid_handle;
    Dword needed = 0;
    for (const auto& d : *drivers) needed = std::max(needed, largest(x, *d));
    if (in.format_size < needed) return invalid_param;
    const auto wanted = Wave::read(x.memory, in.format);
    if (flags & match_tag && in.tag && in.tag != wanted.tag) return invalid_param;
    for (const auto& d : *drivers) {
        if (flags & 0x300000 && !find_tag(x, *d, wanted.tag)) continue; // CONVERT, SUGGEST
        const auto offer = [&](Dword index, const Format& f) {
            auto now = x.memory.read<FormatDetails<Char>>(out);
            now.format = in.format;
            now.format_size = in.format_size;
            x.memory.write(out, now);
            put_format(x, in.format, f.wave, in.format_size);
            put_details<Char>(x, out, index, f);
            return Dword(x.guest(callback, {d->id, out, instance, d->support})) != 0;
        };
        const auto matches = [&](const Wave& w) {
            return (!(flags & match_channels) || w.channels == wanted.channels) && (!(flags & match_rate) || w.rate == wanted.rate) &&
                   (!(flags & match_bits) || w.bits == wanted.bits);
        };
        if (flags & 0x200000) {
            if (const auto to = suggest(x, *d, wanted, {}, 0, in.format_size); to && matches(*to))
                if (!offer(0, {*to, format_text(*to), d->support})) return 0;
            continue;
        }
        for (const auto& t : tags(x, *d)) {
            if (flags & match_tag && !(flags & 0x100000) && t.tag != wanted.tag) continue;
            if (!x.arg(0) && t.tag == tag_pcm && !(d->support & support_converter) && !(flags & 0x100000)) continue;
            for (Dword i = 0; i < t.formats; ++i) {
                const auto f = standard_format(x, *d, t, i);
                if (!f || !matches(f->wave)) continue;
                if (flags & 0x100000 && query_stream(x, *d, wanted, f->wave)) continue;
                if (!offer(i, *f)) return 0;
            }
        }
    }
    return 0;
}

// ---- Streams -----------------------------------------------------------

Dword open_stream(Context& x, Stream& s, Dword flags) {
    auto& d = *s.driver;
    if (d.codec) {
        if (flags & 2) return not_possible; // ACM_STREAMOPENF_ASYNC
        s.codec = d.codec->open(s.from, s.to);
        return s.codec ? 0 : not_possible;
    }
    const auto a = s.from.bytes(), b = s.to.bytes();
    s.instance = std::make_shared<Scratch>(x, sizeof(StreamInstance) + a.size() + b.size());
    const Va at = *s.instance;
    StreamInstance i{};
    i.size = sizeof(i);
    i.from = at + sizeof(i);
    i.to = i.from + a.size();
    i.flags = flags;
    x.memory.write(at, i);
    x.memory.write(i.from, a.data(), a.size());
    x.memory.write(i.to, b.data(), b.size());
    return message(x, d, dm_open, at);
}
Dword query_stream(Context& x, const Driver& d, const Wave& from, const Wave& to) {
    if (d.codec) return d.codec->open(from, to) ? 0 : not_possible;
    Stream s{std::make_shared<Driver>(d), from, to, nullptr, nullptr};
    return open_stream(x, s, 1);
}

Va acmStreamOpen(Context& x) {
    const auto flags = x.u32(7);
    if (!x.arg(2) || !x.arg(3) || (!x.arg(0) && !(flags & 1))) return invalid_param;
    if (flags & ~0x70007u) return invalid_flag;
    const auto drivers = candidates(x, x.arg(1));
    if (!drivers) return invalid_handle;
    if (x.arg(0) && !(flags & 1)) x.memory.write<Va>(x.arg(0), 0);
    if (x.arg(4)) return not_possible; // no driver filters
    auto s = std::make_shared<Stream>();
    s->from = Wave::read(x.memory, x.arg(2));
    s->to = Wave::read(x.memory, x.arg(3));
    for (const auto& d : *drivers) {
        if (!find_tag(x, *d, s->from.tag) || !find_tag(x, *d, s->to.tag)) continue;
        s->driver = d;
        if (open_stream(x, *s, flags)) continue;
        if (flags & 1) return 0; // ACM_STREAMOPENF_QUERY
        auto& m = manager(x);
        const auto handle = m.next += 16;
        m.streams[handle] = std::move(s);
        x.put(0, handle);
        return 0;
    }
    return not_possible;
}

Va acmStreamClose(Context& x) {
    auto& m = manager(x);
    const auto s = m.stream(x.arg(0));
    if (!s) return invalid_handle;
    if (x.u32(1)) return invalid_flag;
    if (!s->codec)
        if (const auto error = message(x, *s->driver, dm_close, *s->instance)) return error;
    m.streams.erase(x.arg(0));
    return 0;
}

// The bytes and sample frames of one block.
struct Unit { std::uint64_t bytes, frames; };
Unit unit(const Wave& w) {
    switch (w.tag) {
    case tag_adpcm: return {w.align, Dword((w.align - 7 * w.channels) * 2 / w.channels + 2)};
    case tag_ima: return {w.align, Dword((w.align - 4 * w.channels) * 2 / w.channels + 1)};
    case tag_gsm: return {65, 320};
    case tag_mp3: return {w.average, w.rate};
    default: return {w.align, 1};
    }
}

Va acmStreamSize(Context& x) {
    const auto s = manager(x).stream(x.arg(0));
    const auto length = x.u32(1), flags = x.u32(3);
    if (!s) return invalid_handle;
    if (!x.arg(2)) return invalid_param;
    if (flags > 1) return invalid_flag;
    x.put<Dword>(2, 0);
    if (!s->codec) {
        Scratch memory(x, sizeof(StreamSize));
        x.memory.write(memory, StreamSize{sizeof(StreamSize), flags, flags ? 0 : length, flags ? length : 0});
        if (const auto error = message(x, *s->driver, dm_size, *s->instance, memory)) return error;
        const auto r = x.memory.read<StreamSize>(memory);
        x.put<Dword>(2, flags ? r.source : r.target);
        return 0;
    }
    const auto a = unit(s->from), b = unit(s->to);
    if (!a.bytes || !b.bytes) return not_possible;
    std::uint64_t result;
    const auto up = [](std::uint64_t n, std::uint64_t d) { return (n + d - 1) / d; };
    if (flags == 0) { // ACM_STREAMSIZEF_SOURCE
        auto frames = s->from.tag == tag_mp3 ? up(length * a.frames, a.bytes) + 2 * 1152 : up(length, a.bytes) * a.frames;
        frames = up(frames * s->to.rate, s->from.rate);
        result = up(frames, b.frames) * b.bytes;
    } else {
        auto frames = length / b.bytes * b.frames;
        frames = frames * s->from.rate / s->to.rate;
        result = s->from.tag == tag_mp3 ? frames * a.bytes / a.frames : frames / a.frames * a.bytes;
    }
    if (!result || result > UINT32_MAX) return not_possible;
    x.put<Dword>(2, Dword(result));
    return 0;
}

constexpr Dword status_done = 0x10000, status_prepared = 0x20000, status_queued = 0x100000;

// Whether the whole of a guest buffer has the wanted access.
bool reachable(const Memory& m, Va address, Dword length, bool write) {
    if (!address || address + length < address) return false;
    for (Va p = address & ~Va{page_size - 1}; p < address + length; p += page_size) {
        const auto rights = m.rights(p);
        if (!(rights & Read) || (write && !(rights & Write)) || rights & Guard) return false;
    }
    return true;
}

Va acmStreamPrepareHeader(Context& x) {
    const auto s = manager(x).stream(x.arg(0));
    const auto address = x.arg(1);
    if (!s) return invalid_handle;
    if (!address || x.memory.read<Dword>(address) < sizeof(Header)) return invalid_param;
    if (x.u32(2)) return invalid_flag;
    auto h = x.memory.read<Header>(address);
    if (h.status & status_prepared) return 0;
    if (!h.source || !h.target || !h.source_length) return invalid_param;
    if (s->codec && h.source_length < s->from.align) return not_possible;
    if (!reachable(x.memory, h.source, h.source_length, false) || !reachable(x.memory, h.target, h.target_length, true)) return invalid_param;
    if (!s->codec)
        if (const auto error = message(x, *s->driver, dm_prepare, *s->instance, address); error && error != not_supported) return error;
    h.status |= status_prepared;
    h.source_used = h.target_used = 0;
    x.memory.write(address, h);
    return 0;
}
Va acmStreamUnprepareHeader(Context& x) {
    const auto s = manager(x).stream(x.arg(0));
    const auto address = x.arg(1);
    if (!s) return invalid_handle;
    if (!address || x.memory.read<Dword>(address) < sizeof(Header)) return invalid_param;
    if (x.u32(2)) return invalid_flag;
    auto h = x.memory.read<Header>(address);
    if (!(h.status & status_prepared)) return unprepared;
    if (h.status & status_queued) return busy;
    if (!s->codec)
        if (const auto error = message(x, *s->driver, dm_unprepare, *s->instance, address); error && error != not_supported) return error;
    h.status &= ~status_prepared;
    x.memory.write(address, h);
    return 0;
}

Va acmStreamConvert(Context& x) {
    const auto s = manager(x).stream(x.arg(0));
    const auto address = x.arg(1);
    const auto flags = x.u32(2);
    if (!s) return invalid_handle;
    if (!address || x.memory.read<Dword>(address) < sizeof(Header)) return invalid_param;
    if (flags & ~0x34u) return invalid_flag;
    auto h = x.memory.read<Header>(address);
    if (!(h.status & status_prepared)) return unprepared;
    if (!s->codec) {
        const auto error = message(x, *s->driver, dm_convert, *s->instance, address);
        if (!error) x.memory.write<Dword>(address + 4, x.memory.read<Dword>(address + 4) | status_done);
        return error;
    }
    if (flags & 0x10) s->codec->reset(); // ACM_STREAMCONVERTF_START
    auto in = read_array<Byte>(x.memory, h.source, h.source_length);
    std::vector<Byte> out;
    auto used = s->codec->convert(in, h.target_length, out);
    if (flags & 0x20 && used < in.size() && s->from.tag == tag_pcm) {
        // The end of the sound fills its last block with silence.
        const auto block = std::size_t(unit(s->to).frames * s->from.align);
        if (block > s->from.align && in.size() - used < block) {
            in.erase(in.begin(), in.begin() + long(used));
            in.resize(block, s->from.bits == 8 ? 0x80 : 0);
            std::vector<Byte> tail;
            if (s->codec->convert(in, h.target_length - out.size(), tail)) {
                out.insert(out.end(), tail.begin(), tail.end());
                used = h.source_length;
            }
        }
    }
    x.memory.write(h.target, out.data(), out.size());
    h.source_used = Dword(used);
    h.target_used = Dword(out.size());
    h.status |= status_done;
    x.memory.write(address, h);
    return 0;
}

Va acmStreamReset(Context& x) {
    const auto s = manager(x).stream(x.arg(0));
    if (!s) return invalid_handle;
    if (x.u32(1)) return invalid_flag;
    if (s->codec) s->codec->reset();
    else message(x, *s->driver, dm_reset, *s->instance);
    return 0;
}

// ---- Choosing a format -------------------------------------------------

struct Selection {
    std::vector<Tag> tags;
    std::vector<std::vector<Format>> formats;
    Va address{};
    bool wide{};
};
struct Selections : State { std::map<Va, std::shared_ptr<Selection>> open; };

Va FormatDialog(Context& x) {
    const auto window = x.arg(0);
    const auto code = x.u32(1);
    if (code == 0x110) x.user("SetPropW", window, 0xc0de, x.arg(3)); // WM_INITDIALOG
    const auto& open = x.core.state<Selections>().open;
    const auto it = open.find(x.user("GetPropW", window, 0xc0de));
    if (it == open.end()) return 0;
    const auto s = it->second;
    const auto item = [&](Dword id, Dword m, Va w, Va l) { return Dword(x.user("SendDlgItemMessageW", window, id, m, w, l)); };
    const auto add = [&](Dword id, const std::u16string& text) {
        Scratch memory(x, 2 * text.size() + 2);
        put_text(x.memory, memory, text.size() + 1, text, true);
        item(id, 0x143, 0, memory); // CB_ADDSTRING
    };
    const auto fill_formats = [&] {
        item(101, 0x14b, 0, 0); // CB_RESETCONTENT
        const auto tag = item(100, 0x147, 0, 0);
        if (tag >= s->tags.size()) return;
        for (const auto& f : s->formats[tag]) add(101, f.name);
        item(101, 0x14e, 0, 0); // CB_SETCURSEL
    };
    const auto end = [&](Va result) {
        x.user("RemovePropW", window, 0xc0de);
        x.user("EndDialog", window, result);
    };
    if (code == 0x110) {
        for (const auto& t : s->tags) add(100, t.name);
        item(100, 0x14e, 0, 0);
        fill_formats();
        return 1;
    }
    if (code != 0x111) return 0; // WM_COMMAND
    const auto id = x.u32(2) & 0xffff;
    if (id == 100 && x.u32(2) >> 16 == 1) fill_formats(); // CBN_SELCHANGE
    if (id == 2) end(canceled);
    if (id == 1) {
        const auto tag = item(100, 0x147, 0, 0), index = item(101, 0x147, 0, 0);
        if (tag >= s->tags.size() || index >= s->formats[tag].size()) return 1;
        const auto& f = s->formats[tag][index];
        const auto c = x.memory.read<Choose>(s->address);
        const auto size = f.wave.tag == tag_pcm ? 16 : f.wave.bytes().size();
        if (size > c.format_size) { end(invalid_param); return 1; }
        put_format(x, c.format, f.wave, c.format_size);
        const Va names = s->address + sizeof(Choose);
        put_text(x.memory, names, 48, s->tags[tag].name, s->wide);
        put_text(x.memory, names + (s->wide ? 96 : 48), 128, f.name, s->wide);
        end(0);
    }
    return id == 1 || id == 2 || id == 100;
}

template<bool Wide> Va format_choose(Context& x) {
    const auto address = x.arg(0);
    constexpr std::size_t names = (48 + 128) * (Wide ? 2 : 1), size = sizeof(Choose) + names + sizeof(ChooseTail);
    static_assert(size == (Wide ? 444 : 268));
    if (!address || x.memory.read<Dword>(address) < size) return invalid_param;
    const auto c = x.memory.read<Choose>(address);
    const auto tail = x.memory.read<ChooseTail>(address + sizeof(Choose) + names);
    if (!c.format || c.format_size < 16) return invalid_param;
    if (c.style & 0x38) return not_supported; // hooks and other templates
    auto s = std::make_shared<Selection>();
    s->address = address;
    s->wide = Wide;
    std::optional<Wave> wanted;
    if (tail.enumerate && tail.enumerate_format) wanted = Wave::read(x.memory, tail.enumerate_format);
    const auto drivers = *candidates(x, 0);
    for (const auto& d : drivers)
        for (const auto& t : tags(x, *d)) {
            if (t.tag == tag_pcm && !(d->support & support_converter)) continue;
            if (wanted && tail.enumerate & match_tag && wanted->tag != t.tag) continue;
            std::vector<Format> formats;
            for (Dword i = 0; i < t.formats; ++i) {
                const auto f = standard_format(x, *d, t, i);
                if (!f) continue;
                if (wanted && ((tail.enumerate & match_channels && f->wave.channels != wanted->channels) ||
                               (tail.enumerate & match_rate && f->wave.rate != wanted->rate) ||
                               (tail.enumerate & match_bits && f->wave.bits != wanted->bits) ||
                               (tail.enumerate & 0x100000 && query_stream(x, *d, *wanted, f->wave)))) continue;
                formats.push_back(*f);
            }
            if (formats.empty()) continue;
            s->tags.push_back(t);
            s->formats.push_back(std::move(formats));
        }
    Template dialog(c.title ? x.text(c.title, Wide) : u"Sound Selection", 230, 74);
    dialog.item(0x82, 0, {8, 10, 48, 10}, 0xffff, u"&Format:");
    dialog.item(0x85, 0x00210003, {58, 8, 164, 100}, 100, u"");
    dialog.item(0x82, 0, {8, 30, 48, 10}, 0xffff, u"&Attributes:");
    dialog.item(0x85, 0x00210003, {58, 28, 164, 100}, 101, u"");
    dialog.item(0x80, 0x00010001, {112, 52, 50, 14}, 1, u"OK");
    dialog.item(0x80, 0x00010000, {172, 52, 50, 14}, 2, u"Cancel");
    Scratch memory(x, dialog.bytes().size());
    x.memory.write(memory, dialog.bytes().data(), dialog.bytes().size());
    const auto token = x.core.next_token++;
    x.core.state<Selections>().open[token] = s;
    const auto result = Long(x.user("DialogBoxIndirectParamW", 0, Va(memory), c.owner, x.core.service("media", "FormatDialog"), token));
    x.core.state<Selections>().open.erase(token);
    return result == -1 ? canceled : Dword(result);
}

// ---- Filters, which no driver has --------------------------------------

Va no_filters(Context&) { return 0; }
Va no_filter(Context& x) { return x.arg(1) ? not_possible : invalid_param; }
Va no_choice(Context& x) { return x.arg(0) ? not_possible : invalid_param; }

} // namespace

#define ACM(name) {"msacm32.dll", #name, name}
#define ACM_AW(name, f) {"msacm32.dll", #name "A", f<char>}, {"msacm32.dll", #name "W", f<char16_t>}
std::span<const Export> acm_exports() {
    static constexpr Export exports[] = {
        ACM(acmGetVersion), ACM(acmMetrics), ACM(acmDriverEnum), ACM(acmDriverID), ACM(acmDriverOpen), ACM(acmDriverClose),
        ACM(acmDriverRemove), ACM(acmDriverPriority), ACM(acmDriverMessage), ACM(acmFormatSuggest), ACM(acmStreamOpen),
        ACM(acmStreamClose), ACM(acmStreamSize), ACM(acmStreamPrepareHeader), ACM(acmStreamUnprepareHeader), ACM(acmStreamConvert),
        ACM(acmStreamReset), {"msacm32.dll", "acmStreamMessage", [](Context&) -> Va { return not_supported; }},
        ACM_AW(acmDriverDetails, driver_details), ACM_AW(acmFormatTagDetails, tag_details), ACM_AW(acmFormatTagEnum, tag_enum),
        ACM_AW(acmFormatDetails, format_details), ACM_AW(acmFormatEnum, format_enum),
        {"msacm32.dll", "acmDriverAddA", driver_add<false>}, {"msacm32.dll", "acmDriverAddW", driver_add<true>},
        {"msacm32.dll", "acmFormatChooseA", format_choose<false>}, {"msacm32.dll", "acmFormatChooseW", format_choose<true>},
        {"msacm32.dll", "acmFilterEnumA", no_filters}, {"msacm32.dll", "acmFilterEnumW", no_filters},
        {"msacm32.dll", "acmFilterTagEnumA", no_filters}, {"msacm32.dll", "acmFilterTagEnumW", no_filters},
        {"msacm32.dll", "acmFilterDetailsA", no_filter}, {"msacm32.dll", "acmFilterDetailsW", no_filter},
        {"msacm32.dll", "acmFilterTagDetailsA", no_filter}, {"msacm32.dll", "acmFilterTagDetailsW", no_filter},
        {"msacm32.dll", "acmFilterChooseA", no_choice}, {"msacm32.dll", "acmFilterChooseW", no_choice},
        {"media", "FormatDialog", FormatDialog},
    };
    return exports;
}

} // namespace transmute::win64::media
