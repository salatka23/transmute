#include "win64/media/ds_device.hpp"
#include "win64/media/registry.hpp"
#include "win64/media/dsound.hpp"

#include <algorithm>
#include <cstring>
#include <map>
#include <variant>

// Device monikers, the enumeration of categories and the filter mapper.
namespace transmute::win64::media::ds {

bool RegisteredPin::allows(const Guid& major, const Guid& sub, bool exact) const {
    const auto fits = [&](const Guid& wanted, const Guid& have) { return wanted == null_guid || wanted == have || (!exact && have == null_guid); };
    return std::ranges::any_of(types, [&](const auto& t) { return fits(major, t[0]) && fits(sub, t[1]); });
}

namespace {

using dsound::device_name, dsound::playback_device;

constexpr Guid category_categories = guid(0xda4e3da0, 0xd07d, 0x11d0, {0xbd, 0x50, 0x00, 0xa0, 0xc9, 0x11, 0xce, 0x86});
constexpr Guid class_midi_renderer = guid(0x07b65360, 0xc445, 0x11ce, {0xaf, 0xde, 0x00, 0xaa, 0x00, 0x6c, 0x14, 0xf4});
constexpr Guid dmo_audio_decoder = guid(0x57f2db8b, 0xe6bb, 0x4513, {0x9d, 0x43, 0xdc, 0xd2, 0xa6, 0x59, 0x31, 0x25});
constexpr Guid dmo_video_decoder = guid(0x4a69b442, 0x28be, 0x4991, {0x96, 0x9c, 0xb5, 0x00, 0xad, 0xf5, 0xd8, 0xa8});

constexpr Guid ole_guid(Dword first) { return guid(first, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}); }
constexpr Guid iid_moniker = ole_guid(0x0f), iid_persist_stream = ole_guid(0x109), iid_parse_name = ole_guid(0x11a), iid_enum_moniker = ole_guid(0x102);

constexpr Dword not_there = hresult(2), not_found = hresult(1168); // ERROR_FILE_NOT_FOUND, ERROR_NOT_FOUND

// ---- FilterData --------------------------------------------------------

// The value the registry keeps of a REGFILTER2: a header, a record for each
// pin with its types and mediums, and the GUIDs they point to.
std::vector<Byte> encode(const Registered& r) {
    std::vector<Byte> out, tail;
    std::size_t head = 16;
    for (const auto& p : r.pins) head += 24 + 16 * p.types.size() + 4 * p.mediums.size();
    const auto put = [&](Dword v) { for (int i = 0; i < 4; ++i) out.push_back(Byte(v >> 8 * i)); };
    const auto refer = [&](std::span<const Byte> bytes) {
        for (std::size_t at = 0; at + bytes.size() <= tail.size(); at += 8)
            if (std::ranges::equal(bytes, std::span(tail).subspan(at, bytes.size()))) return Dword(head + at);
        tail.insert(tail.end(), bytes.begin(), bytes.end());
        return Dword(head + tail.size() - bytes.size());
    };
    put(2), put(r.merit), put(Dword(r.pins.size())), put(0);
    Dword number = '0', type = '0';
    for (const auto& p : r.pins) {
        put(fourcc(char(number++), 'p', 'i', '3'));
        put(p.flags), put(p.instances), put(Dword(p.types.size())), put(Dword(p.mediums.size()));
        put(p.category == null_guid ? 0 : refer(p.category));
        type = '0';
        for (const auto& t : p.types) {
            put(fourcc(char(type++), 't', 'y', '3')), put(0);
            const auto major = refer(t[0]);
            put(major), put(refer(t[1]));
        }
        for (const auto& m : p.mediums) put(refer(m));
    }
    out.insert(out.end(), tail.begin(), tail.end());
    return out;
}

std::optional<Registered> decode(std::span<const Byte> data) {
    std::size_t at = 0;
    bool good = true;
    const auto get = [&] {
        Dword v{};
        if (at + 4 > data.size()) return good = false, v;
        std::memcpy(&v, data.data() + at, 4);
        at += 4;
        return v;
    };
    const auto fetch = [&](Dword from, auto& out) {
        if (from > data.size() || data.size() - from < sizeof out) good = false;
        else std::memcpy(&out, data.data() + from, sizeof out);
    };
    if (get() != 2) return {};
    Registered r;
    r.merit = get();
    const auto pins = get();
    get();
    for (Dword i = 0; good && i < pins; ++i) {
        auto& p = r.pins.emplace_back();
        get();
        p.flags = get(), p.instances = get();
        const auto types = get(), mediums = get(), category = get();
        if (category) fetch(category, p.category);
        for (Dword t = 0; good && t < types; ++t) {
            get(), get();
            auto& type = p.types.emplace_back();
            const auto major = get(), sub = get();
            if (major) fetch(major, type[0]);
            if (sub) fetch(sub, type[1]);
        }
        for (Dword m = 0; good && m < mediums; ++m) fetch(get(), p.mediums.emplace_back());
    }
    return good ? std::optional(r) : std::nullopt;
}

// A REGFILTER2 of either version in guest memory.
Registered read_registered(Context& x, Va at) {
    const auto& m = x.memory;
    Registered r{m.read<Dword>(at + 4), {}};
    const auto id = [&](Va p) { return p ? m.read<Guid>(p) : null_guid; };
    const auto first = m.read<Dword>(at) == 1;
    const auto count = m.read<Dword>(at + 8);
    auto pin = m.read<Va>(at + 16);
    for (Dword i = 0; i < count; ++i, pin += first ? 56 : 48) {
        auto& p = r.pins.emplace_back();
        Dword types;
        Va list;
        if (first) {
            const auto flags = m.read<std::array<Dword, 4>>(pin + 8); // rendered, output, zero, many
            p.flags = (flags[0] ? pin_renderer : 0) | (flags[1] ? pin_output : 0) | (flags[2] ? pin_zero : 0) | (flags[3] ? pin_many : 0);
            types = m.read<Dword>(pin + 40), list = m.read<Va>(pin + 48);
        } else {
            p.flags = m.read<Dword>(pin), p.instances = m.read<Dword>(pin + 4);
            types = m.read<Dword>(pin + 8), list = m.read<Va>(pin + 16);
            p.mediums = read_array<std::array<Byte, 24>>(m, m.read<Va>(pin + 32), m.read<Dword>(pin + 24));
            p.category = id(m.read<Va>(pin + 40));
        }
        for (const auto& t : read_array<std::array<Va, 2>>(m, list, types)) p.types.push_back({id(t[0]), id(t[1])});
    }
    return r;
}

// The same in one block from CoTaskMemAlloc.
Va write_registered(Context& x, const Registered& r) {
    std::size_t size = 24 + 48 * r.pins.size();
    for (const auto& p : r.pins) size += 48 * p.types.size() + 24 * p.mediums.size() + 16;
    const auto base = x.task_alloc(size);
    auto& m = x.memory;
    auto pin = base + 24, more = pin + 48 * r.pins.size();
    const auto place = [&](const auto& v) { m.write(more, v); return std::exchange(more, more + sizeof v); };
    m.write(base, std::array<Dword, 4>{2, r.merit, Dword(r.pins.size()), 0});
    m.write(base + 16, r.pins.empty() ? 0 : pin);
    for (const auto& p : r.pins) {
        std::vector<std::array<Va, 2>> types;
        for (const auto& t : p.types) {
            const auto major = place(t[0]);
            types.push_back({major, place(t[1])});
        }
        const auto list = more;
        for (const auto& t : types) place(t);
        const auto mediums = more;
        for (const auto& medium : p.mediums) place(medium);
        const auto category = p.category == null_guid ? 0 : place(p.category);
        m.write(pin, std::array<Va, 6>{p.flags | Va(p.instances) << 32, types.size(), types.empty() ? 0 : list, p.mediums.size(),
                                       p.mediums.empty() ? 0 : mediums, category});
        pin += 48;
    }
    return base;
}

// ---- Devices -----------------------------------------------------------

using Value = std::variant<std::u16string, Dword, std::vector<Byte>>;
using Values = std::map<std::u16string, Value>;

struct OwnFilter { Guid id; std::u16string_view name; Registered data; };

const std::vector<OwnFilter>& own_filters() {
    using Types = std::vector<std::array<Guid, 2>>;
    const auto in = [](Types t, Dword flags = 0) { return RegisteredPin{flags, 1, std::move(t), {}, {}}; };
    const auto out = [](Types t, Dword flags = 0) { return RegisteredPin{pin_output | flags, 1, std::move(t), {}, {}}; };
    static const std::vector<OwnFilter> all{
        {class_async_reader, u"File Source (Async.)", {merit_unlikely, {out({{major_stream, null_guid}})}}},
        {class_avi_splitter, u"AVI Splitter", {merit_normal, {in({{major_stream, stream_avi}}), out({{major_video, null_guid}}), out({{major_audio, null_guid}}, pin_zero)}}},
        {class_wave_parser, u"Wave Parser", {merit_unlikely, {in({{major_stream, stream_wave}, {major_stream, stream_au}, {major_stream, stream_aiff}}), out({{major_audio, null_guid}})}}},
        {class_mpeg1_splitter, u"MPEG-I Stream Splitter",
         {merit_normal, {in({{major_stream, stream_mpeg1_audio}, {major_stream, stream_mpeg1_system}, {major_stream, stream_mpeg1_video_cd}}),
                         out({{major_audio, mpeg1_packet}, {major_audio, audio_mpeg1_payload}, {major_audio, audio_mp3}}, pin_zero),
                         out({{major_video, mpeg1_packet}, {major_video, mpeg1_payload}}, pin_zero)}}},
        {class_avi_decompressor, u"AVI Decompressor", {merit_normal, {in({{major_video, null_guid}}), out({{major_video, null_guid}})}}},
        {class_acm_wrapper, u"ACM Wrapper", {merit_normal, {in({{major_audio, null_guid}}), out({{major_audio, audio_pcm}})}}},
        {class_mpeg_audio_decoder, u"MPEG Audio Decoder", {0x03680001, {in({{major_audio, mpeg1_packet}, {major_audio, audio_mpeg1_payload}, {major_audio, mpeg1_payload}}), out({{major_audio, audio_pcm}})}}},
        {class_mp3_decoder, u"MPEG Layer-3 Decoder", {0x00810000, {in({{major_audio, audio_mp3}}), out({{major_audio, audio_pcm}})}}},
        {class_mpeg_video_decoder, u"MPEG Video Decoder", {0x40000001, {in({{major_video, mpeg1_packet}, {major_video, mpeg1_payload}}), out({{major_video, null_guid}})}}},
        {class_smart_tee, u"Smart Tee", {merit_do_not_use, {in({{null_guid, null_guid}}), out({{null_guid, null_guid}}), out({{null_guid, null_guid}})}}},
        {class_avi_mux, u"AVI Mux", {merit_do_not_use, {in({{null_guid, null_guid}}, pin_many), out({{major_stream, stream_avi}})}}},
        {class_file_writer, u"File writer", {merit_do_not_use, {in({{null_guid, null_guid}}, pin_renderer)}}},
        {class_video_renderer, u"Video Renderer", {merit_unlikely, {in({{major_video, null_guid}}, pin_renderer)}}},
        {class_default_video_renderer, u"Video Renderer", {merit_preferred, {in({{major_video, null_guid}}, pin_renderer)}}},
    };
    return all;
}

struct OwnCategory { Guid id; std::u16string_view name; Dword merit; };
constexpr OwnCategory own_categories[] = {
    {category_filters, u"DirectShow Filters", merit_normal},
    {category_audio_renderer, u"Audio Renderers", merit_normal},
    {category_midi_renderer, u"Midi Renderers", merit_normal},
    {category_video_compressor, u"Video Compressors", merit_do_not_use},
    {category_audio_compressor, u"Audio Compressors", merit_do_not_use},
    {category_audio_input, u"Audio Capture Sources", merit_do_not_use},
    {category_video_input, u"Video Capture Sources", merit_do_not_use},
};

enum class Kind { software, managed, dmo };
struct Device {
    Kind kind{};
    std::u16string path; // "{category}\\instance", or the two GUIDs of a DMO

    std::u16string display() const {
        return (kind == Kind::software ? u"@device:sw:" : kind == Kind::managed ? u"@device:cm:" : u"@device:dmo:") + path;
    }
    std::u16string category() const { return path.substr(0, path.find(u'\\')); }
    std::u16string instance() const {
        const auto at = path.find(u'\\');
        return at == path.npos ? std::u16string() : path.substr(at + 1);
    }
    // Where the registry has its values. Devices of the class manager are made anew each time.
    std::pair<Va, std::u16string> key() const {
        if (kind == Kind::managed) return {RegistryKey::user, u"Software\\Microsoft\\ActiveMovie\\devenum\\" + path};
        const auto name = instance();
        return {RegistryKey::classes, u"CLSID\\" + category() + u"\\Instance" + (name.empty() ? u"" : u"\\" + name)};
    }
    std::array<Guid, 2> dmo() const { // the object and its category
        return {parse_guid(path.substr(0, 38)).value_or(null_guid), parse_guid(path.size() > 38 ? path.substr(38) : u"").value_or(null_guid)};
    }
};
Device software(const Guid& category, const std::u16string& instance) { return {Kind::software, guid_text(category) + u'\\' + instance}; }
Device managed(const Guid& category, const std::u16string& instance) { return {Kind::managed, guid_text(category) + u'\\' + instance}; }

bool same(std::u16string_view a, std::u16string_view b) {
    return std::ranges::equal(a, b, [](char16_t c, char16_t d) {
        const auto low = [](char16_t e) { return e >= u'A' && e <= u'Z' ? char16_t(e + 32) : e; };
        return low(c) == low(d);
    });
}

// Devices found by asking the system for them.
std::vector<std::pair<Device, Values>> system_devices(Context& x, const Guid& category) {
    std::vector<std::pair<Device, Values>> out;
    const auto add = [&](const std::u16string& name, const Guid& id, Dword merit, const Guid& major, Values more) {
        more[u"FriendlyName"] = name;
        more[u"CLSID"] = guid_text(id);
        more[u"FilterData"] = encode({merit, {{pin_renderer, 1, {{major, null_guid}}, {}, {}}}});
        out.emplace_back(managed(category, name), std::move(more));
    };
    // The mapper and the devices of one kind that winmm has.
    const auto winmm = [&](const std::string& kind, const std::u16string& mapper, const Guid& id, const Guid& major, const std::u16string& number) {
        const auto count = Long(Dword(x.system("winmm.dll", kind + "GetNumDevs")));
        Scratch caps(x, 96);
        for (Long i = -1; i < count; ++i) {
            if (Dword(x.system("winmm.dll", kind + "GetDevCapsW", Va(std::int64_t(i)), caps, 84))) continue;
            add(i < 0 ? mapper : x.text(caps + 8, true), id, merit_do_not_use, major, {{number, Dword(i)}});
        }
    };
    if (category == category_audio_renderer) {
        add(u"Default DirectSound Device", class_dsound_renderer, merit_preferred, major_audio, {{u"DSGuid", guid_text(null_guid)}});
        add(u"DirectSound: " + std::u16string(device_name), class_dsound_renderer, merit_do_not_use, major_audio, {{u"DSGuid", guid_text(playback_device)}});
        winmm("waveOut", u"Default WaveOut Device", class_wave_renderer, major_audio, u"WaveOutId");
    }
    if (category == category_video_compressor)
        for (auto& c : video_compressors(x)) {
            add(c.name, class_avi_compressor, merit_do_not_use, major_video, {{u"FccHandler", c.handler}});
            out.back().first = managed(category, c.handler);
            out.back().second[u"FilterData"] = encode({merit_do_not_use, {{0, 1, {{major_video, null_guid}}, {}, {}}, {pin_output, 1, {{major_video, null_guid}}, {}, {}}}});
        }
    if (category == category_midi_renderer) winmm("midiOut", u"Default MidiOut Device", class_midi_renderer, major_midi, u"MidiOutId");
    if (category == category_filters) // registered through IFilterMapper
        for (const auto& name : RegistryKey::open(x, RegistryKey::classes, u"Filter").keys()) {
            const auto id = parse_guid(name);
            if (!id) continue;
            Values values;
            const auto key = RegistryKey::open(x, RegistryKey::classes, u"CLSID\\" + name);
            const auto friendly = key ? key.text(u"") : std::nullopt;
            values[u"FriendlyName"] = friendly && !friendly->empty() ? *friendly : name;
            values[u"CLSID"] = name;
            Registered r{key.number(u"Merit").value_or(0), {}};
            const auto pins = key ? key.open(u"Pins") : RegistryKey();
            for (const auto& p : pins.keys()) {
                const auto pin = pins.open(p);
                auto& to = r.pins.emplace_back();
                const auto flag = [&](std::u16string_view what, Dword bit) { if (pin.number(what).value_or(0)) to.flags |= bit; };
                flag(u"IsRendered", pin_renderer), flag(u"Direction", pin_output), flag(u"AllowedZero", pin_zero), flag(u"AllowedMany", pin_many);
                const auto types = pin.open(u"Types");
                for (const auto& major : types.keys())
                    for (const auto& sub : types.open(major).keys())
                        to.types.push_back({parse_guid(major).value_or(null_guid), parse_guid(sub).value_or(null_guid)});
            }
            values[u"FilterData"] = encode(r);
            out.emplace_back(managed(category, name), std::move(values));
        }
    return out;
}

Registered dmo_data(Context& x, const Guid& id) {
    Registered r{merit_normal + 0x800, {}};
    constexpr Dword limit = 64;
    Scratch cells(x, 32 + 2 * limit * 32);
    x.memory.write(cells, id);
    if (failed(Dword(x.system("msdmo.dll", "DMOGetTypes", cells, limit, cells + 16, cells + 32, limit, cells + 20, cells + 32 + limit * 32)))) return r;
    const auto counts = x.memory.read<std::array<Dword, 2>>(cells + 16);
    r.pins.push_back({0, 1, read_array<std::array<Guid, 2>>(x.memory, cells + 32, counts[0]), {}, {}});
    r.pins.push_back({pin_output, 1, read_array<std::array<Guid, 2>>(x.memory, cells + 32 + limit * 32, counts[1]), {}, {}});
    return r;
}

std::vector<Device> dmo_devices(Context& x, const Guid& category) {
    std::vector<Device> out;
    Scratch cells(x, 48);
    x.memory.write(cells, category);
    if (failed(Dword(x.system("msdmo.dll", "DMOEnum", cells, 0, 0, 0, 0, 0, cells + 16)))) return out;
    const auto list = Ptr::take(x.memory.read<Va>(cells + 16));
    while (Dword(x.invoke(list.get(), 3, 1, cells + 24, 0, 0)) == s_ok)
        out.push_back({Kind::dmo, guid_text(x.memory.read<Guid>(cells + 24)) + guid_text(category)});
    return out;
}

std::optional<Value> own_value(Context& x, const Device& d, std::u16string_view name) {
    const auto pick = [&](Values values) -> std::optional<Value> {
        const auto found = std::ranges::find_if(values, [&](const auto& v) { return same(v.first, name); });
        return found == values.end() ? std::nullopt : std::optional(std::move(found->second));
    };
    if (d.kind == Kind::managed) {
        const auto category = parse_guid(d.category());
        if (!category) return {};
        for (auto& [other, values] : system_devices(x, *category)) if (same(other.path, d.path)) return pick(std::move(values));
        return {};
    }
    const auto category = parse_guid(d.category()), id = parse_guid(d.instance());
    if (!category || !id) return {};
    if (*category == category_filters)
        for (const auto& f : own_filters())
            if (f.id == *id) return pick({{u"FriendlyName", std::u16string(f.name)}, {u"CLSID", guid_text(f.id)}, {u"FilterData", encode(f.data)}});
    if (*category == category_categories)
        for (const auto& c : own_categories)
            if (c.id == *id) return pick({{u"FriendlyName", std::u16string(c.name)}, {u"CLSID", guid_text(c.id)}, {u"Merit", c.merit}});
    return {};
}

std::optional<Value> value_of(Context& x, const Device& d, const std::u16string& name, Dword& hr) {
    hr = s_ok;
    if (d.kind == Kind::dmo) {
        const auto id = d.dmo()[0];
        if (same(name, u"FriendlyName")) {
            Scratch cells(x, 16 + 160);
            x.memory.write(cells, id);
            if (failed(Dword(x.system("msdmo.dll", "DMOGetName", cells, cells + 16)))) return hr = e_fail, std::nullopt;
            return x.text(cells + 16, true);
        }
        if (same(name, u"FilterData")) return encode(dmo_data(x, id));
        return hr = not_found, std::nullopt;
    }
    const auto [root, path] = d.key();
    if (const auto key = RegistryKey::open(x, root, path)) {
        if (auto v = key.text(name)) return std::move(*v);
        if (const auto v = key.number(name)) return *v;
        if (auto v = key.bytes(name)) return std::move(*v);
    }
    auto own = own_value(x, d, name);
    if (!own) hr = not_there;
    return own;
}

// ---- Property bags -----------------------------------------------------

struct Variant { std::uint16_t type; std::array<std::uint16_t, 3> reserved; Va value, more; };
static_assert(sizeof(Variant) == 24);
constexpr std::uint16_t vt_empty = 0, vt_i4 = 3, vt_bstr = 8, vt_bytes = 0x2011; // VT_ARRAY | VT_UI1

extern const Interface bag_type, moniker_type;

struct PropertyBag : Object {
    Device device;
    std::vector<const Interface*> interfaces() const override { return {&bag_type}; }

    Va Read(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        Dword hr;
        const auto v = value_of(x, device, x.text(x.arg(1), true), hr);
        if (!v) return hr;
        auto out = x.memory.read<Variant>(x.arg(2));
        const auto type = v->index() == 0 ? vt_bstr : v->index() == 1 ? vt_i4 : vt_bytes;
        if (out.type != vt_empty && out.type != type) return e_invalid_arg;
        out.type = type;
        if (const auto* text = std::get_if<std::u16string>(&*v)) {
            Scratch copy(x, 2 * text->size() + 2);
            x.memory.write(copy, text->data(), 2 * text->size());
            out.value = x.system("oleaut32.dll", "SysAllocStringLen", copy, text->size());
        } else if (const auto* number = std::get_if<Dword>(&*v)) {
            out.value = *number;
        } else {
            const auto& bytes = std::get<2>(*v);
            out.value = x.system("oleaut32.dll", "SafeArrayCreateVector", 17, 0, bytes.size());
            Scratch cell(x, 8);
            x.system("oleaut32.dll", "SafeArrayAccessData", out.value, cell);
            x.memory.write(x.memory.read<Va>(cell), bytes.data(), bytes.size());
            x.system("oleaut32.dll", "SafeArrayUnaccessData", out.value);
        }
        x.memory.write(x.arg(2), out);
        return s_ok;
    }
    Va Write(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        if (device.kind == Kind::dmo) return e_access_denied;
        const auto v = x.memory.read<Variant>(x.arg(2));
        const auto name = x.text(x.arg(1), true);
        std::vector<Byte> bytes;
        if (v.type == vt_bytes) {
            Scratch cells(x, 16);
            x.system("oleaut32.dll", "SafeArrayGetLBound", v.value, 1, cells);
            x.system("oleaut32.dll", "SafeArrayGetUBound", v.value, 1, cells + 4);
            const auto bounds = x.memory.read<std::array<Long, 2>>(cells);
            x.system("oleaut32.dll", "SafeArrayAccessData", v.value, cells + 8);
            bytes = read_array<Byte>(x.memory, x.memory.read<Va>(cells + 8), std::size_t(std::max(0, bounds[1] - bounds[0] + 1)));
            x.system("oleaut32.dll", "SafeArrayUnaccessData", v.value);
        } else if (v.type != vt_bstr && v.type != vt_i4) return e_invalid_arg;
        const auto [root, path] = device.key();
        const auto key = RegistryKey::create(x, root, path);
        if (!key) return e_access_denied;
        if (v.type == vt_bstr) key.set(name, v.value ? x.text(v.value, true) : u"");
        else if (v.type == vt_i4) key.set(name, Dword(v.value));
        else key.set(name, bytes);
        return s_ok;
    }
};
constexpr Method bag_methods[] = {MEDIA_METHOD(PropertyBag, Read), MEDIA_METHOD(PropertyBag, Write)};
constexpr Interface bag_type{"DevicePropertyBag", iid_property_bag, nullptr, bag_methods};

// ---- Monikers ----------------------------------------------------------

struct Moniker : Object {
    Device device;
    std::vector<const Interface*> interfaces() const override { return {&moniker_type}; }

    Va GetClassID(Context& x) { return x.put(1, class_device_moniker) ? s_ok : e_invalid_arg; }
    Va IsDirty(Context&) { return s_false; }
    Va BindToObject(Context& x) {
        const auto wanted = x.arg(3), out = x.arg(4);
        if (!out) return e_pointer;
        x.memory.write(out, Va{});
        if (!wanted) return e_pointer;
        Scratch cells(x, 64);
        const auto create = [&](const Guid& id, const Guid& type, Ptr& object) {
            x.memory.write(cells, id);
            x.memory.write(cells + 16, type);
            x.memory.write(cells + 32, Va{});
            const auto hr = Dword(x.system("ole32.dll", "CoCreateInstance", cells, 0, 1, cells + 16, cells + 32));
            if (!failed(hr)) object = Ptr::take(x.memory.read<Va>(cells + 32));
            return hr;
        };
        Ptr object;
        if (device.kind == Kind::dmo) {
            if (const auto hr = create(class_dmo_wrapper, iid_filter, object); failed(hr)) return hr;
            const auto wrapper = x.query(object.get(), iid_dmo_wrapper);
            if (!wrapper) return e_no_interface;
            x.memory.write(cells, device.dmo());
            if (const auto hr = Dword(x.invoke(wrapper.get(), 3, cells, cells + 16)); failed(hr)) return hr;
        } else {
            Dword hr;
            const auto text = value_of(x, device, u"CLSID", hr);
            if (!text) return hr;
            const auto id = text->index() ? std::nullopt : parse_guid(std::get<0>(*text));
            if (!id) return e_fail;
            if (hr = create(*id, iid_filter, object); failed(hr)) return hr;
            if (const auto persist = x.query(object.get(), iid_persist_bag)) {
                const auto bag = x.core.make<PropertyBag>();
                bag->device = device;
                const auto p = Ptr::take(bag->pointer(bag_type));
                if (hr = Dword(x.invoke(persist.get(), 5, p.get(), 0)); failed(hr)) return hr;
            }
        }
        return Dword(x.invoke(object.get(), 0, wanted, out));
    }
    Va BindToStorage(Context& x) {
        if (!x.arg(3) || !x.arg(4)) return e_pointer;
        x.put(4, Va{});
        const auto id = x.id(3);
        const auto bag = x.core.make<PropertyBag>();
        bag->device = device;
        return x.give(x.arg(4), bag, id);
    }
    Va Reduce(Context& x) {
        if (!x.arg(4)) return e_pointer;
        x.add_ref(x.arg(0));
        x.put(4, x.arg(0));
        return 0x000401e2u; // MK_S_REDUCED_TO_SELF
    }
    Va Enum(Context& x) { return x.put(2, Va{}) ? s_ok : e_pointer; }
    Va IsEqual(Context& x) {
        if (!x.arg(1)) return e_invalid_arg;
        const auto other = x.core.as<Moniker>(x.arg(1));
        return other && other->device.kind == device.kind && same(other->device.path, device.path) ? s_ok : s_false;
    }
    Va Hash(Context& x) {
        Dword h = Dword(device.kind);
        for (const auto c : device.path) h = h * 31 + (c >= u'A' && c <= u'Z' ? c + 32 : c);
        return x.put(1, h) ? s_ok : e_pointer;
    }
    Va IsRunning(Context&) { return s_false; }
    Va GetDisplayName(Context& x) {
        if (!x.arg(3)) return e_pointer;
        x.put(3, x.task_string(device.display()));
        return s_ok;
    }
    Va IsSystemMoniker(Context& x) {
        x.put(1, Dword{});
        return s_false;
    }
};
constexpr Method moniker_persist_methods[] = {MEDIA_METHOD(Moniker, GetClassID)};
constexpr Interface moniker_persist_type{"MonikerPersist", iid_persist, nullptr, moniker_persist_methods};
constexpr Method moniker_stream_methods[] = {MEDIA_METHOD(Moniker, IsDirty), MEDIA_MISSING(Load), MEDIA_MISSING(Save), MEDIA_MISSING(GetSizeMax)};
constexpr Interface moniker_stream_type{"MonikerPersistStream", iid_persist_stream, &moniker_persist_type, moniker_stream_methods};
constexpr Method moniker_methods[] = {
    MEDIA_METHOD(Moniker, BindToObject), MEDIA_METHOD(Moniker, BindToStorage), MEDIA_METHOD(Moniker, Reduce), MEDIA_MISSING(ComposeWith),
    MEDIA_METHOD(Moniker, Enum), MEDIA_METHOD(Moniker, IsEqual), MEDIA_METHOD(Moniker, Hash), MEDIA_METHOD(Moniker, IsRunning),
    MEDIA_MISSING(GetTimeOfLastChange), MEDIA_MISSING(Inverse), MEDIA_MISSING(CommonPrefixWith), MEDIA_MISSING(RelativePathTo),
    MEDIA_METHOD(Moniker, GetDisplayName), MEDIA_MISSING(ParseDisplayName), MEDIA_METHOD(Moniker, IsSystemMoniker)};
constexpr Interface moniker_type{"DeviceMoniker", iid_moniker, &moniker_stream_type, moniker_methods};

Ptr make_moniker(Context& x, Device d) {
    const auto m = x.core.make<Moniker>();
    m->device = std::move(d);
    return Ptr::take(m->pointer(moniker_type));
}

extern const Interface enum_moniker_type;
struct EnumMoniker : Object {
    std::vector<Device> devices;
    std::size_t at{};
    std::vector<const Interface*> interfaces() const override { return {&enum_moniker_type}; }
    Va Next(Context& x) {
        if (!x.arg(2)) return e_pointer;
        const auto wanted = x.u32(1);
        Dword count = 0;
        for (; count < wanted && at < devices.size(); ++count) x.memory.write(x.arg(2) + 8 * count, make_moniker(x, devices[at++]).detach());
        x.put(3, count);
        return count == wanted ? s_ok : s_false;
    }
    Va Skip(Context& x) {
        const auto left = devices.size() - at;
        at += std::min<std::size_t>(left, x.u32(1));
        return x.u32(1) <= left ? s_ok : s_false;
    }
    Va Reset(Context&) { return at = 0, s_ok; }
    Va Clone(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto copy = x.core.make<EnumMoniker>();
        copy->devices = devices;
        copy->at = at;
        return x.give(x.arg(1), copy, enum_moniker_type);
    }
};
constexpr Method enum_moniker_methods[] = {MEDIA_METHOD(EnumMoniker, Next), MEDIA_METHOD(EnumMoniker, Skip), MEDIA_METHOD(EnumMoniker, Reset),
                                           MEDIA_METHOD(EnumMoniker, Clone)};
constexpr Interface enum_moniker_type{"EnumDeviceMoniker", iid_enum_moniker, nullptr, enum_moniker_methods};

extern const Interface parse_type;
struct NameParser : Object {
    std::vector<const Interface*> interfaces() const override { return {&parse_type}; }
    Va ParseDisplayName(Context& x) {
        if (!x.arg(2) || !x.arg(4)) return e_pointer;
        x.put(4, Va{});
        const auto name = x.text(x.arg(2), true);
        constexpr std::pair<std::u16string_view, Kind> prefixes[] = {
            {u"@device:sw:", Kind::software}, {u"@device:cm:", Kind::managed}, {u"@device:dmo:", Kind::dmo}};
        for (const auto& [prefix, kind] : prefixes) {
            if (name.size() <= prefix.size() || !same(std::u16string_view(name).substr(0, prefix.size()), prefix)) continue;
            Device d{kind, name.substr(prefix.size())};
            if (kind == Kind::dmo && (d.path.size() != 76 || d.dmo()[0] == null_guid)) break;
            x.put(3, Dword(name.size()));
            x.put(4, make_moniker(x, std::move(d)).detach());
            return s_ok;
        }
        return 0x800401e4u; // MK_E_SYNTAX
    }
};
constexpr Method parse_methods[] = {MEDIA_METHOD(NameParser, ParseDisplayName)};
constexpr Interface parse_type{"DeviceNameParser", iid_parse_name, nullptr, parse_methods};

// ---- Categories --------------------------------------------------------

enum : Dword { only_managed = 0x10, only_dmo = 0x20, only_pnp = 0x40, only_filters = 0x80, only_mask = 0xf0 }; // CDEF_DEVMON_*

std::vector<Device> devices_of(Context& x, const Guid& category, Dword flags) {
    const auto chosen = [&](Dword kind) { return !(flags & only_mask) || flags & kind; };
    std::vector<Device> out;
    if (chosen(only_managed)) {
        // What programs stored for generated devices ends here, as they are generated again.
        RegistryKey::erase(x, RegistryKey::user, u"Software\\Microsoft\\ActiveMovie\\devenum\\" + guid_text(category));
        for (auto& [d, values] : system_devices(x, category)) out.push_back(std::move(d));
    }
    if (chosen(only_filters)) {
        if (category == category_filters) for (const auto& f : own_filters()) out.push_back(software(category, guid_text(f.id)));
        if (category == category_categories) for (const auto& c : own_categories) out.push_back(software(category, guid_text(c.id)));
        for (const auto& name : RegistryKey::open(x, RegistryKey::classes, u"CLSID\\" + guid_text(category) + u"\\Instance").keys()) {
            auto d = software(category, name);
            if (std::ranges::none_of(out, [&](const Device& o) { return o.kind == d.kind && same(o.path, d.path); })) out.push_back(std::move(d));
        }
    }
    if (chosen(only_dmo)) {
        if (category == category_filters)
            for (const auto& c : {dmo_audio_decoder, dmo_video_decoder}) std::ranges::move(dmo_devices(x, c), std::back_inserter(out));
        else if (category != category_categories) std::ranges::move(dmo_devices(x, category), std::back_inserter(out));
    }
    return out;
}

extern const Interface device_enum_type;
struct DeviceEnum : Object {
    std::vector<const Interface*> interfaces() const override { return {&device_enum_type}; }
    Va CreateClassEnumerator(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        x.put(2, Va{});
        auto found = devices_of(x, x.id(1), x.u32(3));
        if (found.empty()) return s_false;
        const auto list = x.core.make<EnumMoniker>();
        list->devices = std::move(found);
        return x.give(x.arg(2), list, enum_moniker_type);
    }
};
constexpr Method device_enum_methods[] = {MEDIA_METHOD(DeviceEnum, CreateClassEnumerator)};
constexpr Interface device_enum_type{"ICreateDevEnum", guid(0x29840822, 0x5b84, 0x11d0, {0xbd, 0x3b, 0x00, 0xa0, 0xc9, 0x11, 0xce, 0x86}), nullptr,
                                     device_enum_methods};

// ---- The filter mapper -------------------------------------------------

struct Match { Device device; std::u16string name; Guid id; Dword merit; };

std::vector<Match> match_filters(Context& x, const Wanted& w) {
    std::vector<std::pair<Guid, Dword>> categories;
    for (const auto& d : devices_of(x, category_categories, 0)) {
        Dword hr;
        const auto id = parse_guid(d.instance());
        const auto merit = value_of(x, d, u"Merit", hr);
        if (id) categories.emplace_back(*id, merit && merit->index() == 1 ? std::get<1>(*merit) : merit_do_not_use);
    }
    std::vector<Match> out;
    const auto fits = [&](const Registered& r, bool output) {
        const auto& types = output ? w.output_types : w.input_types;
        const auto& medium = output ? w.output_medium : w.input_medium;
        const auto& category = output ? w.output_category : w.input_category;
        return std::ranges::any_of(r.pins, [&](const RegisteredPin& p) {
            return bool(p.flags & pin_output) == output && (output || !w.renders || p.flags & pin_renderer)
                && (types.empty() || std::ranges::any_of(types, [&](const auto& t) { return p.allows(t[0], t[1], w.exact); }))
                && (!medium || p.mediums.empty() || std::ranges::find(p.mediums, *medium) != p.mediums.end()) && (!category || p.category == *category);
        });
    };
    for (const auto& [category, category_merit] : categories) {
        if (category_merit < w.merit) continue;
        for (auto& d : devices_of(x, category, 0)) {
            Dword hr;
            const auto data = value_of(x, d, u"FilterData", hr);
            const auto r = data && data->index() == 2 ? decode(std::get<2>(*data)) : std::nullopt;
            if (!r || r->merit < w.merit || ((w.input || w.renders) && !fits(*r, false)) || (w.output && !fits(*r, true))) continue;
            Match m{d, {}, {}, r->merit};
            if (const auto v = value_of(x, d, u"FriendlyName", hr); v && !v->index()) m.name = std::get<0>(*v);
            if (d.kind == Kind::dmo) m.id = d.dmo()[0];
            else if (const auto v = value_of(x, d, u"CLSID", hr); v && !v->index()) m.id = parse_guid(std::get<0>(*v)).value_or(null_guid);
            out.push_back(std::move(m));
        }
    }
    std::ranges::stable_sort(out, std::greater{}, &Match::merit);
    return out;
}

extern const Interface mapper3_type, mapper1_type, filter_data_type, enum_reg_type;

struct EnumRegFilters : Object {
    std::vector<std::pair<Guid, std::u16string>> found;
    std::size_t at{};
    std::vector<const Interface*> interfaces() const override { return {&enum_reg_type}; }
    Va Next(Context& x) {
        if (!x.arg(2)) return e_pointer;
        const auto wanted = x.u32(1);
        Dword count = 0;
        for (; count < wanted && at < found.size(); ++count, ++at) {
            const auto& [id, name] = found[at];
            const auto p = x.task_alloc(24 + 2 * name.size() + 2); // REGFILTER
            x.memory.write(p, id);
            x.memory.write(p + 16, p + 24);
            put_text(x.memory, p + 24, name.size() + 1, name, true);
            x.memory.write(x.arg(2) + 8 * count, p);
        }
        x.put(3, count);
        return count == wanted ? s_ok : s_false;
    }
    Va Skip(Context& x) {
        const auto left = found.size() - at;
        at += std::min<std::size_t>(left, x.u32(1));
        return x.u32(1) <= left ? s_ok : s_false;
    }
    Va Reset(Context&) { return at = 0, s_ok; }
    Va Clone(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto copy = x.core.make<EnumRegFilters>();
        copy->found = found;
        copy->at = at;
        return x.give(x.arg(1), copy, enum_reg_type);
    }
};
constexpr Method enum_reg_methods[] = {MEDIA_METHOD(EnumRegFilters, Next), MEDIA_METHOD(EnumRegFilters, Skip), MEDIA_METHOD(EnumRegFilters, Reset),
                                       MEDIA_METHOD(EnumRegFilters, Clone)};
constexpr Interface enum_reg_type{"IEnumRegFilters", old_guid(0x56a868a4), nullptr, enum_reg_methods};

constexpr Dword e_bad_key = vfw_error(0x3f2);

struct FilterMapper : Object {
    std::vector<const Interface*> interfaces() const override { return {&mapper3_type, &mapper1_type, &filter_data_type}; }

    static std::u16string class_path(const Guid& id) { return u"CLSID\\" + guid_text(id); }

    Va CreateCategory(Context& x) {
        const auto id = x.id(1);
        const auto key = RegistryKey::create(x, RegistryKey::classes, software(category_categories, guid_text(id)).key().second);
        if (!key) return e_access_denied;
        key.set(u"CLSID", guid_text(id));
        key.set(u"FriendlyName", x.text(x.arg(3), true));
        key.set(u"Merit", x.u32(2));
        return s_ok;
    }
    static Device place(Context& x, unsigned category, unsigned instance, unsigned id) {
        return software(x.arg(category) ? x.id(category) : category_filters, x.arg(instance) ? x.text(x.arg(instance), true) : guid_text(x.id(id)));
    }
    Va UnregisterFilter(Context& x) {
        if (!x.arg(3)) return e_invalid_arg;
        const auto [root, path] = place(x, 1, 2, 3).key();
        return RegistryKey::erase(x, root, path) ? s_ok : not_there;
    }
    Va RegisterFilter(Context& x) {
        if (!x.arg(1) || !x.arg(2) || !x.arg(6)) return e_pointer;
        const auto out = x.arg(3);
        const auto version = x.memory.read<Dword>(x.arg(6));
        if (version != 1 && version != 2) return e_invalid_arg;
        const auto data = encode(read_registered(x, x.arg(6)));
        auto d = place(x, 4, 5, 1);
        if (out) if (const auto given = x.memory.read<Va>(out)) if (const auto m = x.core.as<Moniker>(given)) d = m->device;
        const auto [root, path] = d.key();
        const auto key = RegistryKey::create(x, root, path);
        if (!key) return e_access_denied;
        key.set(u"FriendlyName", x.text(x.arg(2), true));
        key.set(u"CLSID", guid_text(x.id(1)));
        key.set(u"FilterData", data);
        if (out && !x.memory.read<Va>(out)) x.memory.write(out, make_moniker(x, d).detach());
        return s_ok;
    }
    Va EnumMatchingFilters(Context& x) {
        if (!x.arg(1)) return e_pointer;
        Wanted w;
        w.exact = x.u32(3), w.merit = x.u32(4), w.input = x.u32(5), w.renders = x.u32(10), w.output = x.u32(11);
        const auto side = [&](unsigned first, auto& types, auto& medium, auto& category) {
            if (x.arg(first + 1)) types = read_array<std::array<Guid, 2>>(x.memory, x.arg(first + 1), x.u32(first));
            if (x.arg(first + 2)) medium = x.memory.read<std::array<Byte, 24>>(x.arg(first + 2));
            if (x.arg(first + 3) && x.id(first + 3) != null_guid) category = x.id(first + 3);
        };
        side(6, w.input_types, w.input_medium, w.input_category);
        side(12, w.output_types, w.output_medium, w.output_category);
        const auto list = x.core.make<EnumMoniker>();
        const auto own = Ptr::take(list->pointer(enum_moniker_type));
        for (auto& m : match_filters(x, w)) list->devices.push_back(std::move(m.device));
        x.add_ref(own.get());
        x.put(1, own.get());
        return s_ok;
    }
    Va GetICreateDevEnum(Context& x) {
        if (!x.arg(1)) return e_pointer;
        return x.give(x.arg(1), x.core.make<DeviceEnum>(), device_enum_type);
    }

    // The first version, which has the pins with the class.
    Va OldRegisterFilter(Context& x) {
        const auto id = x.id(1);
        const auto key = RegistryKey::create(x, RegistryKey::classes, u"Filter\\" + guid_text(id)), own = RegistryKey::create(x, RegistryKey::classes, class_path(id));
        if (!key || !own) return e_bad_key;
        key.set(u"", x.text(x.arg(2), true));
        own.set(u"Merit", x.u32(3));
        return s_ok;
    }
    Va OldRegisterPin(Context& x) {
        const auto id = x.id(1);
        if (!RegistryKey::open(x, RegistryKey::classes, class_path(id))) return e_bad_key;
        const auto key = RegistryKey::create(x, RegistryKey::classes, class_path(id) + u"\\Pins\\" + x.text(x.arg(2), true));
        if (!key) return e_bad_key;
        key.set(u"IsRendered", Dword(x.u32(3) != 0));
        key.set(u"Direction", Dword(x.u32(4) != 0));
        key.set(u"AllowedZero", Dword(x.u32(5) != 0));
        key.set(u"AllowedMany", Dword(x.u32(6) != 0));
        if (x.arg(7) && x.id(7) != null_guid) key.set(u"ConnectsToFilter", guid_text(x.id(7)));
        if (x.arg(8)) key.set(u"ConnectsToPin", x.text(x.arg(8), true));
        return s_ok;
    }
    Va OldRegisterPinType(Context& x) {
        const auto pin = class_path(x.id(1)) + u"\\Pins\\" + x.text(x.arg(2), true);
        if (!RegistryKey::open(x, RegistryKey::classes, pin)) return e_bad_key;
        return RegistryKey::create(x, RegistryKey::classes, pin + u"\\Types\\" + guid_text(x.id(3)) + u'\\' + guid_text(x.id(4))) ? s_ok : e_bad_key;
    }
    Va OldUnregisterFilter(Context& x) {
        const auto name = guid_text(x.id(1));
        if (!RegistryKey::erase(x, RegistryKey::classes, u"Filter\\" + name)) return e_bad_key;
        RegistryKey::erase(x, RegistryKey::classes, u"CLSID\\" + name + u"\\Pins");
        return s_ok;
    }
    Va OldUnregisterPin(Context& x) {
        return RegistryKey::erase(x, RegistryKey::classes, class_path(x.id(1)) + u"\\Pins\\" + x.text(x.arg(2), true)) ? s_ok : e_bad_key;
    }
    Va OldEnumMatchingFilters(Context& x) {
        if (!x.arg(1)) return e_pointer;
        Wanted w;
        w.merit = x.u32(2), w.input = x.u32(3), w.renders = x.u32(6), w.output = x.u32(7);
        w.input_types = {{x.id(4), x.id(5)}};
        w.output_types = {{x.id(8), x.id(9)}};
        const auto list = x.core.make<EnumRegFilters>();
        const auto own = Ptr::take(list->pointer(enum_reg_type));
        for (auto& m : match_filters(x, w)) list->found.emplace_back(m.id, std::move(m.name));
        x.add_ref(own.get());
        x.put(1, own.get());
        return s_ok;
    }

    Va ParseFilterData(Context& x) {
        if (!x.arg(1) || !x.arg(3)) return e_pointer;
        const auto r = decode(read_array<Byte>(x.memory, x.arg(1), x.u32(2)));
        if (!r) return e_invalid_arg;
        // The caller frees the structure, but not the cell that points to it.
        struct Cell : media::State { Va at{}; };
        auto& cell = x.core.state<Cell>();
        if (!cell.at) cell.at = x.task_alloc(8);
        x.memory.write(cell.at, write_registered(x, *r));
        x.put(3, cell.at);
        return s_ok;
    }
    Va CreateFilterData(Context& x) {
        if (!x.arg(1) || !x.arg(2) || !x.arg(3)) return e_pointer;
        const auto data = encode(read_registered(x, x.arg(1)));
        const auto p = x.task_alloc(data.size());
        x.memory.write(p, data.data(), data.size());
        x.put(2, p);
        x.put(3, Dword(data.size()));
        return s_ok;
    }
};
constexpr Method mapper2_methods[] = {MEDIA_METHOD(FilterMapper, CreateCategory), MEDIA_METHOD(FilterMapper, UnregisterFilter),
                                      MEDIA_METHOD(FilterMapper, RegisterFilter), MEDIA_METHOD(FilterMapper, EnumMatchingFilters)};
constexpr Interface mapper2_type{"IFilterMapper2", guid(0xb79bb0b0, 0x33c1, 0x11d1, {0xab, 0xe1, 0x00, 0xa0, 0xc9, 0x05, 0xf3, 0x75}), nullptr, mapper2_methods};
constexpr Method mapper3_methods[] = {MEDIA_METHOD(FilterMapper, GetICreateDevEnum)};
constexpr Interface mapper3_type{"IFilterMapper3", guid(0xb79bb0b1, 0x33c1, 0x11d1, {0xab, 0xe1, 0x00, 0xa0, 0xc9, 0x05, 0xf3, 0x75}), &mapper2_type,
                                 mapper3_methods};
constexpr Method mapper1_methods[] = {
    {"RegisterFilter", bound<FilterMapper, &FilterMapper::OldRegisterFilter>}, MEDIA_MISSING(RegisterFilterInstance),
    {"RegisterPin", bound<FilterMapper, &FilterMapper::OldRegisterPin>}, {"RegisterPinType", bound<FilterMapper, &FilterMapper::OldRegisterPinType>},
    {"UnregisterFilter", bound<FilterMapper, &FilterMapper::OldUnregisterFilter>}, MEDIA_MISSING(UnregisterFilterInstance),
    {"UnregisterPin", bound<FilterMapper, &FilterMapper::OldUnregisterPin>},
    {"EnumMatchingFilters", bound<FilterMapper, &FilterMapper::OldEnumMatchingFilters>}};
constexpr Interface mapper1_type{"IFilterMapper", old_guid(0x56a868a3), nullptr, mapper1_methods};
constexpr Method filter_data_methods[] = {MEDIA_METHOD(FilterMapper, ParseFilterData), MEDIA_METHOD(FilterMapper, CreateFilterData)};
constexpr Interface filter_data_type{"IAMFilterData", guid(0x97f7c4d4, 0x547b, 0x4a5f, {0x83, 0x32, 0x53, 0x64, 0x30, 0xad, 0x2e, 0x4d}), nullptr,
                                     filter_data_methods};

} // namespace

std::vector<Found> find_filters(Context& x, const Wanted& wanted) {
    std::vector<Found> out;
    for (auto& m : match_filters(x, wanted)) out.push_back({make_moniker(x, std::move(m.device)), std::move(m.name), m.id, m.merit});
    return out;
}

std::shared_ptr<Object> make_filter_mapper(Context& x) { return x.core.make<FilterMapper>(); }

std::span<const Class> ds_device_classes() {
    static constexpr Class classes[] = {
        {class_device_enum, [](Context& x) -> std::shared_ptr<Object> { return x.core.make<DeviceEnum>(); }},
        {class_device_moniker, [](Context& x) -> std::shared_ptr<Object> { return x.core.make<NameParser>(); }},
        {class_filter_mapper, make_filter_mapper},
        {class_filter_mapper2, make_filter_mapper},
    };
    return classes;
}

} // namespace transmute::win64::media::ds
