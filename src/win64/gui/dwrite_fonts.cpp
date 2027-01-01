#include "win64/gui/dwrite_render.hpp"

#include "win64/gui/font_resources.hpp"
#include "win64/gui/unicode.hpp"
#include "win64/runtime/files.hpp"

#include <algorithm>
#include <set>

namespace transmute::win64::dwrite {
namespace {

namespace fonts = offscreen::fonts;
using sfnt::tag;
using Id = std::pair<std::u16string, std::u16string>;

constexpr Facet file_facets[]{{"FontFile", 6}};
constexpr Interface file_ids[]{{iid::font_file, 0}};
constexpr Class file_class{file_facets, file_ids};
constexpr Facet local_facets[]{{"LocalLoader", 7}};
constexpr Interface local_ids[]{{iid::font_file_loader, 0}, {iid::local_font_file_loader, 0}};
constexpr Class local_class{local_facets, local_ids};
constexpr Facet loader_facets[]{{"FileLoader", 4}};
constexpr Interface loader_ids[]{{iid::font_file_loader, 0}};
constexpr Class loader_class{loader_facets, loader_ids};
constexpr Facet memory_facets[]{{"MemoryLoader", 6}};
constexpr Interface memory_ids[]{{iid::font_file_loader, 0}, {iid::in_memory_font_file_loader, 0}};
constexpr Class memory_class{memory_facets, memory_ids};
constexpr Facet stream_facets[]{{"FileStream", 7}};
constexpr Interface stream_ids[]{{iid::font_file_stream, 0}};
constexpr Class stream_class{stream_facets, stream_ids};
constexpr Facet face_facets[]{{"FontFace", 60}, {"FaceReference", 20}};
constexpr Interface face_ids[]{
    {iid::font_face, 0}, {iid::font_face1, 0}, {iid::font_face2, 0}, {iid::font_face3, 0}, {iid::font_face4, 0},
    {iid::font_face5, 0}, {iid::font_face6, 0}, {iid::font_face_reference, 1}, {iid::font_face_reference1, 1}};
constexpr Class face_class{face_facets, face_ids};
constexpr Facet reference_facets[]{{"FaceReference", 20}};
constexpr Interface reference_ids[]{{iid::font_face_reference, 0}, {iid::font_face_reference1, 0}};
constexpr Class reference_class{reference_facets, reference_ids};
constexpr Facet strings_facets[]{{"LocalizedStrings", 9}};
constexpr Interface strings_ids[]{{iid::localized_strings, 0}};
constexpr Class strings_class{strings_facets, strings_ids};
constexpr Facet collection_facets[]{{"FontCollection", 14}};
constexpr Interface collection_ids[]{{iid::font_collection, 0}, {iid::font_collection1, 0},
                                     {iid::font_collection2, 0}, {iid::font_collection3, 0}};
constexpr Class collection_class{collection_facets, collection_ids};
constexpr Facet family_facets[]{{"FontFamily", 14}, {"FontList", 10}};
constexpr Interface family_ids[]{{iid::font_family, 0}, {iid::font_family1, 0}, {iid::font_family2, 0},
                                 {iid::font_list, 1}, {iid::font_list1, 1}, {iid::font_list2, 1}};
constexpr Class family_class{family_facets, family_ids};
constexpr Facet list_facets[]{{"FontList", 10}};
constexpr Interface list_ids[]{{iid::font_list, 0}, {iid::font_list1, 0}, {iid::font_list2, 0}};
constexpr Class list_class{list_facets, list_ids};
constexpr Facet font_facets[]{{"Font", 24}};
constexpr Interface font_ids[]{{iid::font, 0}, {iid::font1, 0}, {iid::font2, 0}, {iid::font3, 0}};
constexpr Class font_class{font_facets, font_ids};
constexpr Facet set_facets[]{{"FontSet", 32}};
constexpr Interface set_ids[]{{iid::font_set, 0}, {iid::font_set1, 0}, {iid::font_set2, 0}, {iid::font_set3, 0}, {iid::font_set4, 0}};
constexpr Class set_class{set_facets, set_ids};
constexpr Facet builder_facets[]{{"FontSetBuilder", 10}};
constexpr Interface builder_ids[]{{iid::font_set_builder, 0}, {iid::font_set_builder1, 0}, {iid::font_set_builder2, 0}};
constexpr Class builder_class{builder_facets, builder_ids};
constexpr Facet string_list_facets[]{{"StringList", 8}};
constexpr Interface string_list_ids[]{{iid::string_list, 0}};
constexpr Class string_list_class{string_list_facets, string_list_ids};
constexpr Facet resource_facets[]{{"FontResource", 15}};
constexpr Interface resource_ids[]{{iid::font_resource, 0}};
constexpr Class resource_class{resource_facets, resource_ids};

constexpr Word host_mark = 0x46485254; // starts the key of a host font
constexpr Word locality_local = 2;

template<class T> void append(std::vector<Byte>& out, const T& value) {
    const auto* p = reinterpret_cast<const Byte*>(&value);
    out.insert(out.end(), p, p + sizeof(T));
}

std::vector<Byte> path_key(const std::u16string& path, std::uint64_t time) {
    std::vector<Byte> key;
    append(key, time);
    for (auto ch : path) append(key, char16_t(ch >= u'a' && ch <= u'z' ? ch - 32 : ch)); // files are the same in any case
    append(key, char16_t{});
    return key;
}

struct Path { std::uint64_t time; std::u16string name; };
std::optional<Path> parse_path(const std::vector<Byte>& key) {
    if (key.size() < 10 || key.size() % 2) return {};
    Path out{};
    std::memcpy(&out.time, key.data(), 8);
    out.name.resize(key.size() / 2 - 5);
    std::memcpy(out.name.data(), key.data() + 8, out.name.size() * 2);
    return out;
}

std::uint64_t file_time(Host& h, Call& c, const std::u16string& path) {
    Block data(h, 64 + path.size() * 2 + 2);
    h.memory.write(data + 64, path.c_str(), path.size() * 2 + 2);
    // WIN32_FILE_ATTRIBUTE_DATA: attributes, then creation, access and write times
    if (!h.system(c, "GetFileAttributesExW", {data + 64, 0, data}) || (data.read<Word>() & 0x10)) return 0;
    std::uint64_t time;
    h.memory.read(data + 20, &time, 8);
    return time;
}

// Bytes a stream hands out, in guest memory for as long as it is used.
struct GuestBytes {
    Host& host;
    Va address{};
    std::uint64_t size{};
    Com owner;
    bool own{};
    explicit GuestBytes(Host& h) : host(h) {}
    ~GuestBytes() { if (own) host.vm.release(address); }
};
std::shared_ptr<GuestBytes> copy_bytes(Host& h, std::span<const Byte> bytes) {
    auto out = std::make_shared<GuestBytes>(h);
    out->address = h.allocate(std::max<std::size_t>(bytes.size(), 16));
    out->own = true;
    out->size = bytes.size();
    if (!bytes.empty()) h.memory.write(out->address, bytes.data(), bytes.size());
    return out;
}

enum class StreamKind { local, resource, memory };
class FileStream final : public Object {
public:
    std::shared_ptr<GuestBytes> bytes;
    std::uint64_t time;
    StreamKind kind;
    std::string id;
    FileStream(Host& h, std::shared_ptr<GuestBytes> b, std::uint64_t t, StreamKind k, std::string i = {})
        : Object(h, stream_class), bytes(std::move(b)), time(t), kind(k), id(std::move(i)) {
        if (!id.empty()) host.store->streams[id] = this;
    }
    ~FileStream() override { if (!id.empty()) host.store->streams.erase(id); }
    Va method(Call& c, unsigned, unsigned slot) override {
        switch (slot) {
        case 3: { // ReadFileFragment
            const auto offset = std::uint64_t(c.arg(2)), size = std::uint64_t(c.arg(3));
            put(c, 1, Va{});
            put_optional(c, 4, Va{});
            if (offset > bytes->size || size > bytes->size - offset) return failure;
            put(c, 1, bytes->address + offset);
            if (kind == StreamKind::resource) put_optional(c, 4, bytes->address + offset);
            return ok;
        }
        case 4: return 0;
        case 5: put(c, 1, bytes->size); return ok;
        case 6:
            if (kind != StreamKind::local) return unsupported;
            put(c, 1, time);
            return ok;
        default: return unsupported;
        }
    }
};

// Reads a file through the interfaces its program gave us.
std::vector<Byte> read_stream(Host& h, Call& c, const Com& loader, Va key, Word size) {
    Block out(h, 64);
    const auto hr = Word(loader.call(c, 3, {key, size, out}));
    if (hr & 0x80000000u) throw Failure{hr};
    Com stream(h, c, out.read<Va>(), true);
    if (!stream) throw Failure{unexpected};
    check(stream.call(c, 5, {out + 8}));
    const auto length = out.read<std::uint64_t>(8);
    std::vector<Byte> bytes;
    if (!length || length > 0x20000000) return bytes;
    check(stream.call(c, 3, {out + 16, 0, length, out + 24}));
    const auto start = out.read<Va>(16);
    if (start) {
        bytes.resize(length);
        h.memory.read(start, bytes.data(), length);
    }
    stream.call(c, 4, {out.read<Va>(24)});
    return bytes;
}

std::shared_ptr<const Contents> parse(std::vector<Byte> bytes) {
    auto out = std::make_shared<Contents>();
    const auto kind = sfnt::u32(bytes, 0);
    const auto count = sfnt::faces(bytes);
    if (!count) return out;
    const bool collection = kind == tag("ttcf");
    out->file_type = collection ? 3 : kind == tag("OTTO") ? 1 : 2;
    out->face_type = collection ? 2 : kind == tag("OTTO") ? 0 : 1;
    out->faces.resize(count);
    out->file = std::make_shared<const fonts::File>(fonts::File{std::move(bytes)});
    for (auto& face : fonts::load(out->file)) if (face->index < count) out->faces[face->index] = face;
    if (std::ranges::none_of(out->faces, [](const auto& f) { return f != nullptr; })) return std::make_shared<Contents>();
    return out;
}

std::shared_ptr<const Contents> hosted(const FacePtr& face) {
    auto out = std::make_shared<Contents>();
    const bool cff = !design(face)->cff ? false : true;
    out->file_type = cff ? 1 : 2;
    out->face_type = cff ? 0 : 1;
    out->file = face->file;
    out->faces = {face};
    return out;
}

// IDWriteLocalFontFileLoader: files named by a path. Host fonts use it too,
// with keys that lead nowhere.
class LocalLoader final : public Object {
public:
    explicit LocalLoader(Host& h) : Object(h, local_class) {}
    Va method(Call& c, unsigned, unsigned slot) override {
        const auto size = word(c, 2);
        if (slot == 3) put(c, 3, Va{});
        if (slot == 4) put(c, 3, Word{});
        if (!c.arg(1) || size > 0x20000) return invalid;
        const auto key = array<Byte>(c, c.arg(1), size);
        const auto path = parse_path(key);
        if (!path) return invalid;
        Word mark;
        std::memcpy(&mark, key.data(), 4);
        const bool host_font = mark == host_mark;
        switch (slot) {
        case 3: { // CreateStreamFromKey
            if (host_font) return file_denied;
            std::string id(key.begin(), key.end());
            if (auto it = host.store->streams.find(id); it != host.store->streams.end())
                return give(c, 3, Ptr<Object>(it->second));
            const auto time = file_time(host, c, path->name);
            if (!time) return file_missing;
            const auto bytes = read_path(c, path->name);
            return give(c, 3, host.make<FileStream>(copy_bytes(host, bytes), time, StreamKind::local, std::move(id)));
        }
        case 4: // GetFilePathLengthFromKey
            if (host_font) return file_missing;
            put(c, 3, Word(path->name.size()));
            return ok;
        case 5: return host_font ? file_missing : text_out(c, 3, word(c, 4), path->name);
        case 6: put(c, 3, host_font ? std::uint64_t{0x01d0000000000000} : path->time); return ok;
        default: return unsupported;
        }
    }
    std::vector<Byte> read_path(Call& c, const std::u16string& path) {
        return gdi::read_guest_file(c, [this](Call& call, std::string_view name, std::initializer_list<Va> args) {
            return host.system(call, name, args);
        }, path);
    }
};

// Fonts a program gave to GDI, by their number in the store.
class ResourceLoader final : public Object {
public:
    explicit ResourceLoader(Host& h) : Object(h, loader_class) {}
    Va method(Call& c, unsigned, unsigned) override {
        put(c, 3, Va{});
        if (!c.arg(1) || word(c, 2) != 4) return invalid;
        const auto it = host.store->faces.find(host.memory.read<Word>(c.arg(1)));
        // An unknown number still opens, as a stream without contents.
        const bool known = it != host.store->faces.end() && it->second->file;
        return give(c, 3, host.make<FileStream>(copy_bytes(host, known ? std::span<const Byte>(it->second->file->bytes) : std::span<const Byte>()), 0, StreamKind::resource));
    }
};

class MemoryLoader final : public Object {
public:
    std::vector<std::shared_ptr<GuestBytes>> files;
    explicit MemoryLoader(Host& h) : Object(h, memory_class) {}
    Va method(Call& c, unsigned, unsigned slot) override {
        switch (slot) {
        case 3: {
            put(c, 3, Va{});
            if (!c.arg(1) || word(c, 2) != 4) return invalid;
            const auto index = host.memory.read<Word>(c.arg(1));
            if (index >= files.size()) return invalid;
            return give(c, 3, host.make<FileStream>(files[index], 0, StreamKind::memory));
        }
        case 4: { // CreateInMemoryFontFileReference(factory, data, size, owner, file)
            put(c, 5, Va{});
            auto& factory = host.get<Factory>(c.arg(1));
            const auto size = word(c, 3);
            if (!c.arg(2) || size > 0x20000000) return invalid;
            std::shared_ptr<GuestBytes> entry;
            if (c.arg(4)) {
                entry = std::make_shared<GuestBytes>(host);
                entry->address = c.arg(2);
                entry->size = size;
                entry->owner = Com(host, c, c.arg(4));
            } else entry = copy_bytes(host, array<Byte>(c, c.arg(2), size));
            files.push_back(std::move(entry));
            if (!factory.registered(address)) return invalid;
            std::vector<Byte> key;
            append(key, Word(files.size() - 1));
            return give(c, 5, file_reference(host, c, address, std::move(key)));
        }
        case 5: return files.size();
        default: return unsupported;
        }
    }
};

} // namespace

Word Store::id(const FacePtr& face) {
    auto [it, fresh] = ids.try_emplace(face.get(), Word(ids.size() + 1));
    if (fresh) faces.emplace(it->second, face); // kept, so that the number stays its own
    return it->second;
}

Object& local_loader(Host& h) {
    if (!h.store->local) {
        auto made = h.make<LocalLoader>();
        h.store->local = Pin<Object>(made.get());
    }
    return *h.store->local;
}

Ptr<Object> make_memory_loader(Host& h) { return h.make<MemoryLoader>(); }

// -------------------------------------------------------------- font files

FontFile::FontFile(Host& h, std::string i, Com l, std::vector<Byte> k)
    : Object(h, file_class), id(std::move(i)), loader(std::move(l)), key(std::move(k)),
      key_memory(std::make_unique<Block>(h, key.size())) {
    if (!key.empty()) h.memory.write(key_memory->address(), key.data(), key.size());
}

const Contents& FontFile::contents(Call& c) {
    if (held) return *held;
    auto& cached = host.store->contents[id];
    if ((held = cached.lock())) return *held;
    std::shared_ptr<const Contents> made;
    if (host.find(loader.get()) && host.as<LocalLoader>(loader.get())) {
        auto& local = host.get<LocalLoader>(loader.get());
        const auto path = parse_path(key);
        Word mark{};
        if (key.size() >= 8) std::memcpy(&mark, key.data(), 4);
        if (mark == host_mark) {
            Word number;
            std::memcpy(&number, key.data() + 4, 4);
            const auto it = host.store->faces.find(number);
            if (it == host.store->faces.end()) throw Failure{file_missing};
            made = hosted(it->second);
        } else {
            if (!path) throw Failure{invalid};
            if (!file_time(host, c, path->name)) throw Failure{file_missing};
            made = parse(local.read_path(c, path->name));
        }
    } else if (host.as<ResourceLoader>(loader.get())) {
        Word number;
        std::memcpy(&number, key.data(), 4);
        const auto it = host.store->faces.find(number);
        if (it == host.store->faces.end()) throw Failure{file_missing};
        made = hosted(it->second);
    } else {
        Pin<FontFile> alive(this);
        made = parse(read_stream(host, c, loader, key_memory->address(), Word(key.size())));
    }
    held = made;
    if (host.store->contents.size() > 256)
        std::erase_if(host.store->contents, [](const auto& kv) { return kv.second.expired(); });
    host.store->contents[id] = held;
    return *held;
}

const Contents& FontFile::usable(Call& c) {
    const auto& out = contents(c);
    if (out.faces.empty()) throw Failure{bad_format};
    return out;
}

Va FontFile::method(Call& c, unsigned, unsigned slot) {
    switch (slot) {
    case 3:
        put(c, 1, key_memory->address());
        put(c, 2, Word(key.size()));
        return ok;
    case 4: return give(c, 1, loader.copy(c));
    case 5: { // Analyze(supported, file type, face type, faces)
        put(c, 1, Word{});
        put(c, 2, Word{});
        put_optional(c, 3, Word{6});
        put(c, 4, Word{});
        const auto& found = contents(c);
        put(c, 1, Word(!found.faces.empty()));
        put(c, 2, found.file_type);
        put_optional(c, 3, found.face_type);
        put(c, 4, Word(found.faces.size()));
        return ok;
    }
    default: return unsupported;
    }
}

Ptr<FontFile> file_reference(Host& h, Call& c, Va loader, std::vector<Byte> key) {
    std::string id;
    auto* local = h.as<LocalLoader>(loader);
    if (local) {
        Word mark{};
        if (key.size() >= 8) std::memcpy(&mark, key.data(), 4);
        if (const auto path = parse_path(key); path && mark != host_mark)
            id = "p" + std::to_string(path->time) + utf8(fold_case(path->name));
        else if (mark == host_mark) {
            Word number;
            std::memcpy(&number, key.data() + 4, 4);
            id = "f" + std::to_string(number);
        }
    } else if (h.as<ResourceLoader>(loader) && key.size() == 4) {
        Word number;
        std::memcpy(&number, key.data(), 4);
        id = "f" + std::to_string(number);
    }
    if (id.empty()) id = "l" + std::to_string(loader) + ':' + std::string(key.begin(), key.end());
    return h.make<FontFile>(std::move(id), Com(h, c, loader), std::move(key));
}

Ptr<FontFile> path_reference(Host& h, Call& c, const std::u16string& path, std::optional<std::uint64_t> time) {
    if (!time) time = file_time(h, c, path);
    else if (!*time) return file_reference(h, c, local_loader(h).address, path_key(path, 0));
    if (!*time) throw Failure{file_missing};
    return file_reference(h, c, local_loader(h).address, path_key(path, *time));
}

Ptr<FontFile> face_file(Host& h, Call& c, const FacePtr& face) {
    const auto number = h.store->id(face);
    std::vector<Byte> key;
    if (face->file) { // a program's own font that GDI loaded
        if (!h.store->resources) {
            auto made = h.make<ResourceLoader>();
            h.store->resources = Pin<Object>(made.get());
        }
        append(key, number);
        return file_reference(h, c, h.store->resources->address, std::move(key));
    }
    append(key, host_mark);
    append(key, number);
    append(key, Word{});
    return file_reference(h, c, local_loader(h).address, std::move(key));
}

std::string Instance::id() const {
    if (file) return file->id + '#' + std::to_string(index);
    return "g" + std::to_string(reinterpret_cast<std::uintptr_t>(face.get()));
}

void Instance::load(Call& c) {
    if (face) return;
    if (!file) throw Failure{unexpected};
    const auto& found = file->usable(c);
    if (index >= found.faces.size()) throw Failure{invalid};
    face = found.faces[index];
    if (!face) throw Failure{bad_format};
}

// ------------------------------------------------------------------- faces

namespace {

std::string face_key(Host& h, const Instance& i) {
    std::string key = i.file && (i.file->id.starts_with('p') || i.file->id.starts_with('l'))
        ? i.id() : "f" + std::to_string(h.store->id(i.face)) + "#0";
    key += '/' + std::to_string(i.simulations);
    for (const auto& a : i.axes) key += '/' + std::to_string(a.tag) + '=' + std::to_string(a.value);
    return key;
}

Word gasp_flags(const Design& d, double pixels) {
    const auto t = d.table(tag("gasp"));
    for (unsigned i = 0; i < sfnt::u16(t, 2); ++i)
        if (pixels <= sfnt::u16(t, 4 + 4 * std::size_t(i))) return sfnt::u16(t, 6 + 4 * std::size_t(i));
    return 0;
}

double scale_of(Call& c, Va matrix) {
    if (!matrix) return 1;
    const auto m = c.memory.read<Matrix>(matrix);
    return std::max(std::hypot(m.xx, m.xy), std::hypot(m.yx, m.yy));
}

// DWRITE_GLYPH_IMAGE_FORMATS: TrueType 1, CFF 2, COLR 4, SVG 8, PNG 16.
Word image_formats_of(const Design& d) {
    Word out = d.cff ? 2 : 1;
    if (d.color) out |= 4;
    if (d.face->file && !d.table(tag("SVG ")).empty()) out |= 8;
    if (d.face->file && (!d.table(tag("sbix")).empty() || !d.table(tag("CBDT")).empty())) out |= 16;
    return out;
}

} // namespace

Word rendering_mode(const Design& d, double pixels, Word measuring, double threshold) {
    if (pixels >= threshold) return 6; // OUTLINE
    if (measuring == 1) return 2;      // GDI_CLASSIC
    if (measuring == 2) return 3;      // GDI_NATURAL
    return !(gasp_flags(d, pixels) & 8) && pixels <= 20 ? 4 : 5; // NATURAL, NATURAL_SYMMETRIC
}

Word grid_fit(const Design& d, double pixels, Word measuring, double threshold) {
    if (pixels >= threshold) return 1; // DISABLED
    return measuring || (gasp_flags(d, pixels) & 5) ? 2 : 1;
}

Metrics gdi_metrics(const Design& d, double pixels) {
    auto m = d.metrics;
    const float scale = float(pixels) / float(d.units); // in Windows' own precision
    const auto snap = [&](auto& v) { v = std::remove_reference_t<decltype(v)>(std::floor(std::floor(float(v) * scale + .5f) / scale + .5f)); };
    std::optional<sfnt::Cell> cell;
    if (!d.face->device_metrics.empty()) cell = sfnt::device_metrics(d.face->device_metrics, 1, int(std::lround(pixels)));
    if (cell) {
        m.ascent = Short(std::round(cell->ascent / scale));
        m.descent = Short(std::round(cell->descent / scale));
    } else { snap(m.ascent); snap(m.descent); }
    snap(m.gap); snap(m.cap); snap(m.x_height); snap(m.underline); snap(m.underline_size); snap(m.strike); snap(m.strike_size);
    snap(m.left); snap(m.top); snap(m.right); snap(m.bottom); snap(m.sub_x); snap(m.sub_y); snap(m.sub_width);
    snap(m.sub_height); snap(m.super_x); snap(m.super_y); snap(m.super_width); snap(m.super_height);
    return m;
}

FontFace::FontFace(Host& h, Factory& f, Instance i, std::string k)
    : Object(h, face_class), visible(&f), factory(&f), instance(std::move(i)), design(instance.design()), key(std::move(k)) {
    factory->faces[key] = this;
}

FontFace::~FontFace() {
    factory->faces.erase(key);
    for (auto& [name, table] : tables) host.vm.release(table);
}

void FontFace::shown(bool on) { visible = on ? Ptr<Factory>(factory.get()) : Ptr<Factory>(); }

double FontFace::gdi_advance(Short glyph, double em, double pixels_per_dip) const {
    return std::floor(scaled(glyph, em * pixels_per_dip) + .5) / pixels_per_dip;
}

Va FontFace::method(Call& c, unsigned facet, unsigned slot) {
    if (facet == 1) return reference_method(c, slot);
    const auto& d = *design;
    const auto sims = instance.simulations;
    switch (slot) {
    case 3: return instance.file ? instance.file->contents(c).face_type : d.cff ? 0 : 1;
    case 4: { // GetFiles
        if (!c.arg(1)) return invalid;
        const auto room = host.memory.read<Word>(c.arg(1));
        put(c, 1, Word{1});
        if (!c.arg(2)) return ok;
        if (!room) return invalid;
        if (!instance.file) instance.file = face_file(host, c, instance.face);
        return give(c, 2, instance.file);
    }
    case 5: return instance.index;
    case 6: return sims;
    case 7: return d.symbol;
    case 8: host.memory.write(c.arg(1), &d.metrics, 20); return 0;
    case 9: return std::min(d.count, 0xffffu);
    case 10: { // GetDesignGlyphMetrics(glyphs, count, metrics, sideways)
        if (!c.arg(1)) return invalid;
        const auto glyphs = array<Short>(c, c.arg(1), word(c, 2));
        if (glyphs.empty()) return ok;
        std::vector<GlyphMetrics> out;
        for (auto g : glyphs) out.push_back(d.glyph_metrics(g, sims));
        if (!c.arg(3)) return bad_pointer;
        store(c, c.arg(3), out);
        return ok;
    }
    case 11: { // GetGlyphIndices(codes, count, glyphs)
        const auto count = word(c, 2);
        if (!c.arg(3)) return invalid;
        if (!c.arg(1)) {
            store(c, c.arg(3), std::vector<Short>(std::min(count, 0x10000u)));
            return invalid;
        }
        std::vector<Short> out;
        for (auto ch : array<Word>(c, c.arg(1), count)) out.push_back(d.glyph(char32_t(ch)));
        store(c, c.arg(3), out);
        return ok;
    }
    case 12: { // TryGetFontTable(tag, data, size, context, exists)
        put(c, 2, Va{});
        put(c, 3, Word{});
        put(c, 4, Va{});
        put(c, 5, Word{});
        const auto name = word(c, 1);
        // The host's own fonts keep their tables, and get some descriptive ones.
        const auto bytes = d.face->file ? d.table(__builtin_bswap32(name))
                                        : offscreen::fonts::described_table(d.face, __builtin_bswap32(name));
        if (bytes.empty()) return ok;
        auto [it, fresh] = tables.try_emplace(name);
        if (fresh) {
            it->second = host.allocate(bytes.size());
            host.memory.write(it->second, bytes.data(), bytes.size());
        }
        put(c, 2, it->second);
        put(c, 3, Word(bytes.size()));
        put(c, 5, Word{1}); // the context stays null, as in Windows
        return ok;
    }
    case 13: return 0; // ReleaseFontTable: tables last as long as the face
    case 14: { // GetGlyphRunOutline(em, glyphs, advances, offsets, count, sideways, rtl, sink)
        const auto em = real(c, 1);
        const auto count = word(c, 5);
        const Va sink = c.arg(8);
        if (!c.arg(2) || !sink) return invalid;
        const auto run = run_glyphs(design, sims, em, word(c, 6) != 0, word(c, 7) != 0, array<Short>(c, c.arg(2), count),
            c.arg(3) ? array<float>(c, c.arg(3), count) : std::vector<float>{},
            c.arg(4) ? array<Offset>(c, c.arg(4), count) : std::vector<Offset>{}, {});
        const auto& glyphs = run.glyphs;
        const bool sideways = run.sideways;
        if (!count) return ok;
        Com::invoke(c, sink, 3, {1}); // SetFillMode: D2D1_FILL_MODE_WINDING
        const auto packed = [](Point p) { Va v; std::memcpy(&v, &p, 8); return v; };
        for (std::size_t i = 0; i < glyphs.size(); ++i) {
            const double x = run.origins[i].x, y = run.origins[i].y;
            const auto path = d.outline(glyphs[i], em, sims);
            const auto place = [&](double px, double py) {
                return sideways ? Point{float(x - py), float(y - px)} : Point{float(x + px), float(y - py)};
            };
            Point last{}, first{};
            bool open = false;
            const auto close = [&] {
                if (open) Com::invoke(c, sink, 8, {1}); // D2D1_FIGURE_END_CLOSED
                open = false;
            };
            std::vector<Point> lines, curves;
            const auto flush = [&] {
                for (auto* list : {&lines, &curves}) {
                    if (list->empty()) continue;
                    Block block(host, list->size() * sizeof(Point));
                    host.memory.write(block, list->data(), list->size() * sizeof(Point));
                    Com::invoke(c, sink, list == &lines ? 6 : 7, {block, list == &lines ? list->size() : list->size() / 3});
                    list->clear();
                }
            };
            for (std::size_t e = 0; e < path.size(); ++e) {
                const auto& p = path[e];
                switch (p.kind) {
                case 0:
                    flush();
                    close();
                    if (e + 1 >= path.size() || path[e + 1].kind == 0 || path[e + 1].kind == 4) break; // a lone point
                    first = last = place(p.x[0], p.y[0]);
                    Com::invoke(c, sink, 5, {packed(first), 0}); // D2D1_FIGURE_BEGIN_FILLED
                    open = true;
                    break;
                case 1:
                    if (!curves.empty()) flush();
                    last = place(p.x[0], p.y[0]);
                    lines.push_back(last);
                    break;
                case 2: {
                    if (!lines.empty()) flush();
                    const auto q = place(p.x[0], p.y[0]), end = place(p.x[1], p.y[1]);
                    curves.push_back({last.x + (q.x - last.x) * 2 / 3, last.y + (q.y - last.y) * 2 / 3});
                    curves.push_back({end.x + (q.x - end.x) * 2 / 3, end.y + (q.y - end.y) * 2 / 3});
                    curves.push_back(last = end);
                    break;
                }
                case 3:
                    if (!lines.empty()) flush();
                    for (int k = 0; k < 3; ++k) curves.push_back(place(p.x[k], p.y[k]));
                    last = curves.back();
                    break;
                default: flush(); close(); break;
                }
            }
            flush();
            close();
        }
        return ok;
    }
    case 15: { // GetRecommendedRenderingMode(em, pixels per DIP, measuring, params, mode)
        put(c, 5, Word{});
        if (!c.arg(4)) return invalid;
        const auto forced = Word(Com::invoke(c, c.arg(4), 7, {}));
        put(c, 5, forced ? forced : rendering_mode(d, double(real(c, 1)) * real(c, 2), word(c, 3), 100));
        return ok;
    }
    case 16: case 19: { // GetGdiCompatibleMetrics(em, pixels per DIP, transform, metrics)
        const double em = real(c, 1), ppd = real(c, 2);
        if (!c.arg(4)) return bad_pointer;
        Metrics out{};
        const bool good = em > 0 && ppd > 0;
        if (good) {
            const double yy = c.arg(3) ? std::abs(host.memory.read<Matrix>(c.arg(3)).yy) : 1;
            out = gdi_metrics(d, em * ppd * (yy > 0 ? yy : 1));
        }
        host.memory.write(c.arg(4), &out, slot == 16 ? 20 : sizeof out);
        return good ? ok : invalid;
    }
    case 17: { // GetGdiCompatibleGlyphMetrics(em, ppd, transform, natural, glyphs, count, metrics, sideways)
        const double em = real(c, 1), ppd = real(c, 2);
        const auto count = word(c, 6);
        if (!c.arg(5)) return invalid;
        const auto glyphs = array<Short>(c, c.arg(5), count);
        std::vector<GlyphMetrics> out;
        const double scale = em * ppd * scale_of(c, c.arg(3)) / d.units;
        for (auto g : glyphs) {
            auto m = d.glyph_metrics(g, sims);
            if (scale > 0) {
                const auto snap = [&](auto& v) { v = std::remove_reference_t<decltype(v)>(std::lround(std::floor(v * scale + .5) / scale)); };
                snap(m.advance); snap(m.left); snap(m.right); snap(m.top); snap(m.height); snap(m.bottom); snap(m.origin);
            }
            out.push_back(m);
        }
        if (out.empty()) return ok;
        if (!c.arg(7)) return bad_pointer;
        store(c, c.arg(7), out);
        return em > 0 && ppd > 0 ? ok : invalid;
    }
    case 18: put(c, 1, d.metrics); return 0;
    case 20: { // GetCaretMetrics: rise, run, offset
        std::array<std::int16_t, 3> caret{1, 0, 0};
        const auto hhea = d.table(tag("hhea"));
        if (hhea.size() >= 24 && sfnt::s16(hhea, 18)) caret = {std::int16_t(sfnt::s16(hhea, 18)), std::int16_t(sfnt::s16(hhea, 20)),
                                                               std::int16_t(sfnt::s16(hhea, 22))};
        if ((sims & oblique_simulation) && !caret[1]) caret = {std::int16_t(d.units), std::int16_t(std::lround(d.units * slope)), 0};
        put(c, 1, caret);
        return 0;
    }
    case 21: { // GetUnicodeRanges(capacity, ranges, count)
        const auto room = word(c, 1);
        put(c, 3, Word{});
        if (room && !c.arg(2)) return invalid;
        return fill(c, 2, room, 3, d.coverage());
    }
    case 22: return d.mono;
    case 23: { // GetDesignGlyphAdvances(count, glyphs, advances, sideways)
        const auto glyphs = array<Short>(c, c.arg(2), word(c, 1));
        std::vector<std::int32_t> out;
        for (auto g : glyphs) out.push_back(word(c, 4) ? std::int32_t(d.glyph_metrics(g, sims).height)
                                                       : std::int32_t(std::lround(d.advance(g))));
        store(c, c.arg(3), out);
        return ok;
    }
    case 24: { // GetGdiCompatibleGlyphAdvances(em, ppd, transform, natural, sideways, count, glyphs, advances)
        const double em = real(c, 1), ppd = real(c, 2);
        const auto count = word(c, 6);
        std::vector<std::int32_t> out(std::min(count, 1u << 24));
        const bool good = em >= 0 && ppd > 0;
        const double scale = em * ppd * scale_of(c, c.arg(3)) / d.units;
        if (good && scale > 0) {
            const auto glyphs = array<Short>(c, c.arg(7), count);
            for (std::size_t i = 0; i < glyphs.size(); ++i) {
                const double v = word(c, 5) ? double(d.glyph_metrics(glyphs[i], sims).height) : d.advance(glyphs[i]);
                out[i] = std::int32_t(std::lround(std::floor(v * scale + .5) / scale));
            }
        }
        store(c, c.arg(8), out);
        return good ? ok : invalid;
    }
    case 25: { // GetKerningPairAdjustments(count, glyphs, adjustments)
        const auto count = word(c, 1);
        if (!c.arg(3) || !count) return invalid;
        std::vector<std::int32_t> out(std::min(count, 1u << 24));
        if (c.arg(2)) {
            const auto glyphs = array<Short>(c, c.arg(2), count);
            for (std::size_t i = 0; i + 1 < glyphs.size(); ++i) out[i] = d.kerning(glyphs[i], glyphs[i + 1]);
        }
        store(c, c.arg(3), out);
        return c.arg(2) ? ok : invalid;
    }
    case 26: return d.face->file && d.kerns();
    case 27: { // GetRecommendedRenderingMode(em, dpi x, dpi y, transform, sideways, threshold, measuring, mode)
        const double pixels = double(real(c, 1)) * std::max(real(c, 2), real(c, 3)) / 96 * scale_of(c, c.arg(4));
        put(c, 8, rendering_mode(d, pixels, word(c, 7), word(c, 6) ? 350 : 100));
        return ok;
    }
    case 28: { // GetVerticalGlyphVariants(count, glyphs, variants)
        const auto glyphs = array<Short>(c, c.arg(2), word(c, 1));
        store(c, c.arg(3), glyphs);
        return ok;
    }
    case 29: return 0;
    case 30: return d.color;
    case 31: case 32: {
        const auto palette = d.table(tag("CPAL"));
        return d.color ? sfnt::u16(palette, slot == 31 ? 4 : 2) : 0;
    }
    case 33: { // GetPaletteEntries(palette, first, count, colors)
        const auto table = d.table(tag("CPAL"));
        if (!d.color || word(c, 1) >= sfnt::u16(table, 4)) return no_color;
        const auto entries = sfnt::u16(table, 2), first = word(c, 2), count = word(c, 3);
        if (first > entries || count > entries - first) return invalid;
        std::vector<float> out;
        for (Word i = 0; i < count; ++i) {
            const auto at = sfnt::u32(table, 8) + 4 * std::size_t(sfnt::u16(table, 12 + 2 * std::size_t(word(c, 1))) + first + i);
            for (const int part : {2, 1, 0, 3}) out.push_back(float(sfnt::u8(table, at + part)) / 255);
        }
        store(c, c.arg(4), out);
        return ok;
    }
    case 34: case 44: { // GetRecommendedRenderingMode(..., measuring, params, mode, grid fit)
        const double pixels = double(real(c, 1)) * std::max(real(c, 2), real(c, 3)) / 96 * scale_of(c, c.arg(4));
        const double threshold = word(c, 6) ? 350 : 100;
        Word mode{}, fit{};
        if (c.arg(8)) {
            mode = Word(Com::invoke(c, c.arg(8), 7, {}));
            if (const auto two = dwrite::query(host, c, c.arg(8), iid::rendering_params2)) fit = Word(two.call(c, 9));
            if (slot == 44) if (const auto three = dwrite::query(host, c, c.arg(8), iid::rendering_params3)) mode = Word(three.call(c, 10));
        }
        put(c, 9, mode ? mode : rendering_mode(d, pixels, word(c, 7), threshold));
        put(c, 10, fit ? fit : grid_fit(d, pixels, word(c, 7), threshold));
        return ok;
    }
    case 35: put(c, 1, address + 8); ++refs; return ok; // the face is its own reference
    case 36: put(c, 1, d.face->panose); return 0;
    case 37: return shown_weight(d, sims);
    case 38: return d.stretch;
    case 39: return shown_style(d, sims);
    case 40: return give_strings(host, c, 1, d.family_names());
    case 41: return give_strings(host, c, 1, d.face_names(sims));
    case 42: {
        put(c, 2, Va{});
        put(c, 3, Word{});
        auto found = d.information(word(c, 1));
        if (found.empty()) return ok;
        put(c, 3, Word{1});
        return give_strings(host, c, 2, std::move(found));
    }
    case 43: return d.has(char32_t(word(c, 1)));
    case 45: return d.has(char32_t(word(c, 1)));
    case 46: return Short(word(c, 1)) < d.count;
    case 47: case 48: put(c, 4, Word{1}); return ok;
    case 49: { // GetGlyphImageFormats(glyph, first size, last size, formats)
        put(c, 4, Word(image_formats_of(d)));
        return ok;
    }
    case 50: return image_formats_of(d);
    case 51:
        if (c.arg(4)) host.memory.write(c.arg(4), std::array<Byte, 56>{});
        put(c, 5, Va{});
        return ok;
    case 52: return 0;
    case 53: return d.axis_values(sims).size();
    case 54: {
        const auto values = d.axis_values(sims);
        if (word(c, 2) < values.size()) return insufficient;
        store(c, c.arg(1), values);
        return ok;
    }
    case 55: return !d.variations.empty();
    case 56:
        if (!instance.file) instance.file = face_file(host, c, instance.face);
        return give(c, 1, make_resource(host, *factory, instance));
    case 57: {
        auto* other = host.as<FontFace>(c.arg(1));
        return other && (other == this || instance.same(other->instance));
    }
    case 58: return give_strings(host, c, 2, d.family_names(word(c, 1) == model_typographic));
    case 59: return give_strings(host, c, 2, d.face_names(sims, word(c, 1) == model_typographic));
    default: return unsupported;
    }
}

Va FontFace::reference_method(Call& c, unsigned slot) {
    if (!instance.file) instance.file = face_file(host, c, instance.face);
    return dwrite::reference_method(c, *factory, instance, slot);
}

Va reference_method(Call& c, Factory& factory, Instance& instance, unsigned slot) {
    auto& h = factory.host;
    switch (slot) {
    case 3: case 17:
        put(c, 1, Va{});
        if (instance.file && instance.index >= instance.file->usable(c).faces.size()) return bad_format;
        return give(c, 1, factory.face(c, instance));
    case 4: {
        put(c, 2, Va{});
        auto other = instance;
        other.simulations = word(c, 1);
        return give(c, 2, factory.face(c, std::move(other)));
    }
    case 5: {
        if (auto* o = h.as<FaceReference>(c.arg(1))) return instance.same(o->instance);
        if (auto* o = h.as<FontFace>(c.arg(1))) {
            if (!o->instance.file) o->instance.file = face_file(h, c, o->instance.face);
            return instance.same(o->instance);
        }
        return 0;
    }
    case 6: return instance.index;
    case 7: return instance.simulations;
    case 8:
        if (!instance.file) instance.file = face_file(h, c, instance.face);
        return give(c, 1, file_reference(h, c, instance.file->loader.get(), instance.file->key));
    case 9: case 10: {
        if (!instance.file) return 0;
        const auto& file = instance.file->contents(c).file;
        return file ? file->bytes.size() : 0;
    }
    case 11: {
        std::uint64_t time{};
        if (instance.file) if (const auto path = parse_path(instance.file->key); path && instance.file->id.starts_with('p')) time = path->time;
        put(c, 1, time);
        return ok;
    }
    case 12: return locality_local;
    case 13: case 14: case 15: case 16: return ok; // everything is here already
    case 18: return instance.axes.size();
    case 19:
        if (word(c, 2) < instance.axes.size()) return insufficient;
        store(c, c.arg(1), instance.axes);
        return ok;
    default: return unsupported;
    }
}

FaceReference::FaceReference(Host& h, Factory& f, Instance i)
    : Object(h, reference_class), factory(&f), instance(std::move(i)) {}
Va FaceReference::method(Call& c, unsigned, unsigned slot) { return reference_method(c, *factory, instance, slot); }

// ----------------------------------------------------------------- strings

LocalizedStrings::LocalizedStrings(Host& h, Strings s) : Object(h, strings_class), strings(std::move(s)) {}

Word give_strings(Host& h, Call& c, unsigned out, Strings strings) {
    put(c, out, Va{});
    return give(c, out, h.make<LocalizedStrings>(std::move(strings)));
}

Va LocalizedStrings::method(Call& c, unsigned, unsigned slot) {
    const auto at = word(c, 1);
    switch (slot) {
    case 3: return strings.size();
    case 4: { // FindLocaleName(name, index, exists)
        put(c, 2, ~Word{});
        put(c, 3, Word{});
        if (!c.arg(1)) return invalid;
        const auto name = c.wide(c.arg(1), 256);
        for (std::size_t i = 0; i < strings.size(); ++i)
            if (same_name(strings[i].first, name)) {
                put(c, 2, Word(i));
                put(c, 3, Word{1});
                break;
            }
        return ok;
    }
    case 5: case 7: {
        const bool good = at < strings.size();
        put(c, 2, good ? Word((slot == 5 ? strings[at].first : strings[at].second).size()) : ~Word{});
        return good ? ok : failure;
    }
    case 6: case 8:
        if (at >= strings.size()) {
            if (c.arg(2) && word(c, 3)) host.memory.write(c.arg(2), char16_t{});
            return failure;
        }
        return text_out(c, 2, word(c, 3), slot == 6 ? strings[at].first : strings[at].second);
    default: return unsupported;
    }
}

namespace {

class StringList final : public Object {
public:
    Strings strings;
    StringList(Host& h, Strings s) : Object(h, string_list_class), strings(std::move(s)) {}
    Va method(Call& c, unsigned, unsigned slot) override {
        if (slot == 3) return strings.size();
        const auto at = word(c, 1);
        if (at >= strings.size()) return invalid;
        const auto& [locale, text] = strings[at];
        switch (slot) {
        case 4: put(c, 2, Word(locale.size())); return ok;
        case 5: return text_out(c, 2, word(c, 3), locale);
        case 6: put(c, 2, Word(text.size())); return ok;
        case 7: return text_out(c, 2, word(c, 3), text);
        default: return unsupported;
        }
    }
};

} // namespace

// ------------------------------------------------------------- collections

unsigned shown_weight(const Design& d, unsigned simulations) {
    return simulations & bold_simulation ? std::max(700u, d.weight) : d.weight;
}
unsigned shown_style(const Design& d, unsigned simulations) {
    return simulations & oblique_simulation ? 1 : d.style;
}

int distance(const Design& d, unsigned simulations, const Wanted& w) {
    constexpr int styles[3][3]{{0, 1, 2}, {2, 0, 1}, {2, 1, 0}}; // wanted, offered
    const int style = styles[std::min(w.style, 2u)][shown_style(d, simulations)];
    const int stretch = std::abs(int(d.stretch) - int(w.stretch)) * 2 + (d.stretch > w.stretch) * (w.stretch <= 5);
    const int have = int(shown_weight(d, simulations)), want = int(w.weight);
    int weight = std::abs(have - want) * 2;
    // Light text prefers lighter faces, bold text heavier ones.
    if (want >= 400 && want <= 500) weight += have > 500 ? 500 : 0;
    else if ((want < 400) != (have < want) && have != want) weight += 500;
    return stretch * 1000000 + style * 100000 + weight * 10 + int(simulations != 0);
}

std::vector<unsigned> matching(const Family& family, const Wanted& w) {
    std::vector<unsigned> order(family.fonts.size());
    std::vector<int> score;
    for (std::size_t i = 0; i < order.size(); ++i) {
        order[i] = unsigned(i);
        score.push_back(distance(*family.fonts[i].design(), family.fonts[i].simulations, w));
    }
    std::ranges::stable_sort(order, {}, [&](unsigned i) { return score[i]; });
    return order;
}

namespace {

// DirectWrite completes a family with the styles it can derive.
void complete(std::vector<Instance>& fonts) {
    std::vector<Instance> made;
    const auto derive = [&](const Instance& i, unsigned extra) {
        auto copy = i;
        copy.simulations |= extra;
        made.push_back(std::move(copy));
    };
    std::set<unsigned> stretches;
    for (const auto& f : fonts) stretches.insert(f.design()->stretch);
    for (const auto stretch : stretches) {
        bool slanted = false, heavy = false;
        const Instance* regular[2]{};
        for (const auto& f : fonts) {
            const auto d = f.design();
            if (d->stretch != stretch) continue;
            slanted |= d->style != 0;
            heavy |= d->weight >= 600;
            auto*& best = regular[d->style != 0];
            if (d->weight < 600 && (!best || std::abs(int(d->weight) - 400) < std::abs(int(best->design()->weight) - 400))) best = &f;
        }
        if (!heavy) for (const auto* r : regular) if (r) derive(*r, bold_simulation);
        if (!slanted) {
            for (const auto& f : fonts) if (const auto d = f.design(); d->stretch == stretch) derive(f, oblique_simulation);
            if (!heavy && regular[0]) derive(*regular[0], bold_simulation | oblique_simulation);
        }
    }
    fonts.insert(fonts.end(), made.begin(), made.end());
}

} // namespace

const Family& Families::load(std::size_t index) {
    auto& family = list.at(index);
    if (family.loaded) return family;
    if (family.fonts.empty() && system) {
        auto faces = fonts::family_faces(family.name);
        if (faces.empty()) faces = interface_faces(family.name);
        for (const auto& face : faces) family.fonts.push_back({face, {}, 0, 0, {}});
        if (model == model_wws) complete(family.fonts);
        std::ranges::stable_sort(family.fonts, {}, [](const Instance& i) {
            const auto d = i.design();
            return std::tuple(d->stretch, shown_weight(*d, i.simulations), shown_style(*d, i.simulations));
        });
    }
    if (family.names.empty() && !family.fonts.empty())
        family.names = family.fonts.front().design()->family_names(model == model_typographic);
    if (family.names.empty()) family.names = {{u"en-us", family.name}};
    family.loaded = true;
    return family;
}

std::optional<std::size_t> Families::find(std::u16string_view name) const {
    const auto folded = fold_case(name);
    for (std::size_t i = 0; i < list.size(); ++i) if (fold_case(list[i].name) == folded) return i;
    for (std::size_t i = 0; i < list.size(); ++i)
        for (const auto& [locale, text] : list[i].names) if (fold_case(text) == folded) return i;
    return {};
}

std::shared_ptr<Families> system_families(Word model) {
    auto out = std::make_shared<Families>();
    out->model = model;
    out->system = true;
    out->generation = fonts::generation();
    std::map<std::u16string, std::u16string> names;
    for (auto& name : fonts::family_names()) names.emplace(fold_case(name), name);
    for (const auto* own : {u"Segoe UI", u"Consolas"})
        if (!names.contains(fold_case(own)) && !interface_faces(own).empty()) names.emplace(fold_case(own), own);
    for (auto& [folded, name] : names) out->list.push_back({std::move(name), {}, {}, false});
    return out;
}

std::shared_ptr<Families> group(std::vector<SetItem> fonts, Word model) {
    auto out = std::make_shared<Families>();
    out->model = model;
    for (auto& f : fonts) {
        auto names = f.property(model == model_typographic ? 2 : 1);
        const auto english = std::ranges::find(names, u"en-us", &Id::first);
        const auto name = english == names.end() ? names.front().second : english->second;
        auto it = std::ranges::find_if(out->list, [&](const Family& o) { return fold_case(o.name) == fold_case(name); });
        if (it == out->list.end()) it = out->list.insert(it, {name, std::move(names), {}, false});
        it->fonts.push_back(std::move(f.instance));
    }
    if (model == model_wws) for (auto& family : out->list) complete(family.fonts);
    return out;
}

FontCollection::FontCollection(Host& h, Factory& f, std::shared_ptr<Families> list, bool counted)
    : Object(h, collection_class), factory(&f), families(std::move(list)) {
    if (counted) visible = Ptr<Factory>(&f);
}

FontCollection::~FontCollection() {
    if (auto it = factory->collections.find(families->model); it != factory->collections.end() && it->second == this)
        factory->collections.erase(it);
}

namespace {

Va expiration_event(Host& h, Call& c, Va& event) {
    if (!event) event = h.system(c, "CreateEventW", {0, 1, 0, 0});
    return event;
}

std::vector<SetItem> items_of(const Families& families, std::optional<std::size_t> only = {}) {
    std::vector<SetItem> out;
    for (std::size_t i = 0; i < families.list.size(); ++i) {
        if (only && *only != i) continue;
        for (const auto& f : const_cast<Families&>(families).load(i).fonts) if (!f.simulations) out.push_back({f, {}});
    }
    return out;
}

Wanted wanted(const std::vector<Axis>& axes) {
    Wanted w;
    for (const auto& a : axes) {
        if (a.tag == weight_axis) w.weight = unsigned(std::clamp(a.value, 1.f, 999.f));
        else if (a.tag == width_axis) {
            for (unsigned i = 1; i <= 9; ++i)
                if (std::abs(percent(i) - a.value) < std::abs(percent(w.stretch) - a.value)) w.stretch = i;
        } else if (a.tag == slant_axis && a.value && !w.style) w.style = 1;
        else if (a.tag == italic_axis && a.value > 0) w.style = 2;
    }
    return w;
}

} // namespace

Ptr<Font> font_of(Host& h, FontCollection& collection, const Instance& instance) {
    auto& all = *collection.families;
    const auto d = instance.design();
    const auto search = [&](std::size_t i) -> Ptr<Font> {
        for (const auto& f : all.load(i).fonts)
            if (f.simulations == instance.simulations && (f.face == instance.face || f.id() == instance.id())) {
                auto family = h.make<FontFamily>(collection, i);
                return h.make<Font>(*family, f);
            }
        return {};
    };
    const auto likely = all.find(d->face->file ? d->family_names(all.model == model_typographic).front().second : d->face->family);
    if (likely) if (auto found = search(*likely)) return found;
    if (&all == collection.factory->system[all.model].get()) return {};
    for (std::size_t i = 0; i < all.list.size(); ++i) if (auto found = search(i)) return found;
    return {};
}

Va FontCollection::method(Call& c, unsigned, unsigned slot) {
    auto& all = *families;
    switch (slot) {
    case 3: return all.list.size();
    case 4: case 8: case 9: {
        put(c, 2, Va{});
        if (word(c, 1) >= all.list.size()) return failure;
        return give(c, 2, host.make<FontFamily>(*this, word(c, 1)));
    }
    case 5: {
        put(c, 2, ~Word{});
        put(c, 3, Word{});
        if (!c.arg(1)) return invalid;
        if (const auto found = all.find(c.wide(c.arg(1), 512))) {
            put(c, 2, Word(*found));
            put(c, 3, Word{1});
        }
        return ok;
    }
    case 6: {
        put(c, 2, Va{});
        auto* face = host.as<FontFace>(c.arg(1));
        if (!face) return invalid;
        auto font = font_of(host, *this, face->instance);
        return font ? give(c, 2, std::move(font)) : no_font;
    }
    case 7: case 12: return give(c, 1, host.make<FontSet>(*factory, items_of(all), false));
    case 10: { // GetMatchingFonts(family, axes, count, list)
        put(c, 4, Va{});
        const auto found = c.arg(1) ? all.find(c.wide(c.arg(1), 512)) : std::nullopt;
        if (!found) return failure;
        auto family = host.make<FontFamily>(*this, *found);
        return give(c, 4, host.make<FontList>(*family, matching(family->family(), wanted(read_axes(c, c.arg(2), word(c, 3))))));
    }
    case 11: return all.model;
    case 13: return expiration_event(host, c, event);
    default: return unsupported;
    }
}

FontFamily::FontFamily(Host& h, FontCollection& c, std::size_t i) : Object(h, family_class), collection(&c), index(i) {}

namespace {

// The IDWriteFontList part that lists and families share.
Va list_method(Call& c, FontFamily& family, std::span<const unsigned> fonts, unsigned slot) {
    auto& h = family.host;
    const auto& all = family.family().fonts;
    const auto at = [&]() -> const Instance* {
        const auto i = word(c, 1);
        return i < fonts.size() ? &all[fonts[i]] : nullptr;
    };
    switch (slot) {
    case 3: return give(c, 1, family.collection);
    case 4: return fonts.size();
    case 5: case 7: {
        put(c, 2, Va{});
        const auto* font = at();
        return font ? give(c, 2, h.make<Font>(family, *font)) : failure;
    }
    case 6: return locality_local;
    case 8: {
        put(c, 2, Va{});
        const auto* font = at();
        if (!font) return failure;
        auto instance = *font;
        if (!instance.file) instance.file = face_file(h, c, instance.face);
        if (instance.axes.empty()) instance.axes = instance.design()->axis_values(instance.simulations);
        return give(c, 2, h.make<FaceReference>(*family.collection->factory, std::move(instance)));
    }
    case 9: {
        std::vector<SetItem> items;
        for (auto i : fonts) if (!all[i].simulations) items.push_back({all[i], {}});
        return give(c, 1, h.make<FontSet>(*family.collection->factory, std::move(items), false));
    }
    default: return unsupported;
    }
}

} // namespace

Va FontFamily::method(Call& c, unsigned facet, unsigned slot) {
    std::vector<unsigned> every(family().fonts.size());
    for (std::size_t i = 0; i < every.size(); ++i) every[i] = unsigned(i);
    if (facet == 1 || slot < 6) return list_method(c, *this, every, slot);
    switch (slot) {
    case 6: return give_strings(host, c, 1, family().names);
    case 7: { // GetFirstMatchingFont(weight, stretch, style, font)
        put(c, 4, Va{});
        const auto order = matching(family(), {word(c, 1), word(c, 2), word(c, 3)});
        if (order.empty()) return no_font;
        return give(c, 4, host.make<Font>(*this, family().fonts[order.front()]));
    }
    case 8: put(c, 4, Va{}); return give(c, 4, host.make<FontList>(*this, matching(family(), {word(c, 1), word(c, 2), word(c, 3)})));
    case 9: return list_method(c, *this, every, 6);
    case 10: return list_method(c, *this, every, 7);
    case 11: return list_method(c, *this, every, 8);
    case 12: put(c, 3, Va{}); return give(c, 3, host.make<FontList>(*this, matching(family(), wanted(read_axes(c, c.arg(1), word(c, 2))))));
    case 13: return list_method(c, *this, every, 9);
    default: return unsupported;
    }
}

FontList::FontList(Host& h, FontFamily& f, std::vector<unsigned> list)
    : Object(h, list_class), family(&f), fonts(std::move(list)) {}
Va FontList::method(Call& c, unsigned, unsigned slot) { return list_method(c, *family, fonts, slot); }

Font::Font(Host& h, FontFamily& f, Instance i)
    : Object(h, font_class), family(&f), instance(std::move(i)), design(instance.design()) {}
unsigned Font::weight() const { return shown_weight(*design, instance.simulations); }
unsigned Font::style() const { return shown_style(*design, instance.simulations); }

Va Font::method(Call& c, unsigned, unsigned slot) {
    const auto& d = *design;
    const auto sims = instance.simulations;
    auto& factory = *family->collection->factory;
    switch (slot) {
    case 3: return give(c, 1, family);
    case 4: return weight();
    case 5: return d.stretch;
    case 6: return style();
    case 7: return d.symbol;
    case 8: return give_strings(host, c, 1, d.face_names(sims));
    case 9: {
        put(c, 2, Va{});
        put(c, 3, Word{});
        auto found = d.information(word(c, 1));
        if (found.empty()) return ok;
        put(c, 3, Word{1});
        return give_strings(host, c, 2, std::move(found));
    }
    case 10: return sims;
    case 11: host.memory.write(c.arg(1), &d.metrics, 20); return 0;
    case 12: put(c, 2, Word(d.has(char32_t(word(c, 1))))); return ok;
    case 13: case 19: put(c, 1, Va{}); return give(c, 1, factory.face(c, instance));
    case 14: put(c, 1, d.metrics); return 0;
    case 15: put(c, 1, d.face->panose); return 0;
    case 16:
        put(c, 3, Word{});
        if (word(c, 1) && !c.arg(2)) return invalid;
        return fill(c, 2, word(c, 1), 3, d.coverage());
    case 17: return d.mono;
    case 18: return d.color;
    case 20: {
        auto* other = host.as<Font>(c.arg(1));
        return other && instance.simulations == other->instance.simulations &&
               (instance.face == other->instance.face || instance.same(other->instance));
    }
    case 21: {
        auto copy = instance;
        if (!copy.file) copy.file = face_file(host, c, copy.face);
        if (copy.axes.empty()) copy.axes = d.axis_values(sims);
        return give(c, 1, host.make<FaceReference>(factory, std::move(copy)));
    }
    case 22: return d.has(char32_t(word(c, 1)));
    case 23: return locality_local;
    default: return unsupported;
    }
}

// -------------------------------------------------------------------- sets

Strings SetItem::property(Word id) const {
    Strings out;
    for (const auto& p : given) if (p.id == id) out.push_back({p.locale, p.value});
    if (!out.empty()) return out;
    const auto d = instance.design();
    const auto sims = instance.simulations;
    const auto number = [](unsigned v) {
        const auto s = std::to_string(v);
        return Strings{{u"", std::u16string(s.begin(), s.end())}};
    };
    switch (id) {
    case 1: return d->family_names();
    case 2: return d->family_names(true);
    case 3: return d->face_names(sims);
    case 4: return d->information(16);
    case 5: return d->information(11);
    case 6: return d->information(17);
    case 10: return number(shown_weight(*d, sims));
    case 11: return number(d->stretch);
    case 12: return number(shown_style(*d, sims));
    case 13: return d->face_names(sims, true);
    default: return {};
    }
}

FontSet::FontSet(Host& h, Factory& f, std::vector<SetItem> list, bool counted)
    : Object(h, set_class), factory(&f), items(std::move(list)) {
    if (counted) {
        visible = Ptr<Factory>(&f);
        factory->set = this;
    }
}
FontSet::~FontSet() { if (factory->set == this) factory->set = nullptr; }

std::vector<Instance> instances(const FontSet& set) {
    std::vector<Instance> out;
    for (const auto& i : set.items) out.push_back(i.instance);
    return out;
}

namespace {

struct WireProperty { Word id, pad; Va value, locale; };
static_assert(sizeof(WireProperty) == 24);

std::vector<SetItem::Property> read_properties(Call& c, Va address, Word count) {
    std::vector<SetItem::Property> out;
    for (const auto& p : array<WireProperty>(c, address, count)) {
        if (!p.id || p.id > 13) throw Failure{invalid};
        out.push_back({p.id, p.value ? c.wide(p.value) : u"", p.locale ? c.wide(p.locale) : u""});
    }
    return out;
}

bool matches(const SetItem& item, const SetItem::Property& wanted) {
    return std::ranges::any_of(item.property(wanted.id), [&](const Id& p) {
        return fold_case(p.second) == fold_case(wanted.value) && (wanted.locale.empty() || p.first.empty() || same_name(p.first, wanted.locale));
    });
}

std::vector<AxisRange> axis_ranges(const SetItem& item) {
    std::vector<AxisRange> out;
    const auto d = item.instance.design();
    if (d->variations.empty()) for (const auto& a : d->axis_values(item.instance.simulations)) out.push_back({a.tag, a.value, a.value});
    else for (const auto& v : d->variations) out.push_back({v.tag, v.low, v.high});
    return out;
}

} // namespace

Va FontSet::method(Call& c, unsigned, unsigned slot) {
    const auto subset = [&](unsigned out, auto&& keep) {
        put(c, out, Va{});
        std::vector<SetItem> chosen;
        for (std::size_t i = 0; i < items.size(); ++i) if (keep(items[i])) chosen.push_back(items[i]);
        return give(c, out, host.make<FontSet>(*factory, std::move(chosen), false));
    };
    const auto best = [&](unsigned out, const std::vector<SetItem::Property>& filter, const Wanted& w) {
        put(c, out, Va{});
        std::vector<SetItem> chosen;
        for (const auto& i : items)
            if (std::ranges::all_of(filter, [&](const auto& p) { return matches(i, p); })) chosen.push_back(i);
        std::ranges::stable_sort(chosen, {}, [&](const SetItem& i) { return distance(*i.instance.design(), i.instance.simulations, w); });
        return give(c, out, host.make<FontSet>(*factory, std::move(chosen), false));
    };
    const auto in_ranges = [&](const SetItem& item, const std::vector<AxisRange>& wanted, bool any) {
        const auto have = axis_ranges(item);
        const auto hit = [&](const AxisRange& w) {
            return std::ranges::any_of(have, [&](const AxisRange& h) { return h.tag == w.tag && h.low <= w.high && h.high >= w.low; });
        };
        return any ? std::ranges::any_of(wanted, hit) : std::ranges::all_of(wanted, hit);
    };
    const auto has_properties = [&](const SetItem& item, const std::vector<SetItem::Property>& wanted, bool any) {
        const auto hit = [&](const auto& p) { return matches(item, p); };
        return any ? std::ranges::any_of(wanted, hit) : std::ranges::all_of(wanted, hit);
    };
    switch (slot) {
    case 3: return items.size();
    case 4: case 22: {
        put(c, 2, Va{});
        if (word(c, 1) >= items.size()) return invalid;
        auto instance = items[word(c, 1)].instance;
        if (!instance.file) instance.file = face_file(host, c, instance.face);
        if (instance.axes.empty()) instance.axes = instance.design()->axis_values(instance.simulations);
        return give(c, 2, host.make<FaceReference>(*factory, std::move(instance)));
    }
    case 5: case 6: { // Find a reference or a face
        put(c, 2, ~Word{});
        put(c, 3, Word{});
        Instance wanted;
        if (auto* r = host.as<FaceReference>(c.arg(1))) wanted = r->instance;
        else if (auto* f = host.as<FontFace>(c.arg(1))) wanted = f->instance;
        else return invalid;
        wanted.load(c);
        for (std::size_t i = 0; i < items.size(); ++i) {
            const auto& have = items[i].instance;
            if (have.simulations != wanted.simulations || (have.face != wanted.face && have.id() != wanted.id())) continue;
            put(c, 2, Word(i));
            put(c, 3, Word{1});
            break;
        }
        return ok;
    }
    case 7: case 8: { // GetPropertyValues(id, [preferred locales,] list)
        const unsigned out = slot == 7 ? 2 : 3;
        put(c, out, Va{});
        if (!word(c, 1) || word(c, 1) > 13) return invalid;
        std::vector<std::u16string> locales;
        if (slot == 8 && c.arg(2)) {
            const auto list = c.wide(c.arg(2)); // "en-us;fr"
            for (std::size_t from = 0; from <= list.size();) {
                const auto end = std::min(list.find(u';', from), list.size());
                locales.push_back(list.substr(from, end - from));
                from = end + 1;
            }
        }
        Strings found;
        std::set<Id> seen;
        for (const auto& item : items) {
            auto values = item.property(word(c, 1));
            if (slot == 8 && !values.empty()) { // one string a font, in the first language it has
                auto chosen = values.front();
                bool matched = false;
                for (const auto& l : locales) {
                    for (const auto& v : values) if (!matched && same_name(v.first, l)) { chosen = v; matched = true; }
                    if (matched) break;
                }
                values = {chosen};
            }
            for (auto& v : values) if (seen.insert(v).second) found.push_back(std::move(v));
        }
        return give(c, out, host.make<StringList>(std::move(found)));
    }
    case 9: { // GetPropertyValues(index, id, exists, values)
        put(c, 3, Word{});
        put(c, 4, Va{});
        if (word(c, 1) >= items.size() || !word(c, 2) || word(c, 2) > 13) return invalid;
        auto values = items[word(c, 1)].property(word(c, 2));
        if (values.empty()) return ok;
        put(c, 3, Word{1});
        return give_strings(host, c, 4, std::move(values));
    }
    case 10: { // GetPropertyOccurrenceCount(property, count)
        const auto wanted = read_properties(c, c.arg(1), 1);
        put(c, 2, Word(std::ranges::count_if(items, [&](const auto& i) { return matches(i, wanted[0]); })));
        return ok;
    }
    case 11: { // GetMatchingFonts(family, weight, stretch, style, set)
        put(c, 5, Va{});
        if (!c.arg(1)) return invalid;
        return best(5, {{1, c.wide(c.arg(1), 512), u""}}, {word(c, 2), word(c, 3), word(c, 4)});
    }
    case 12: {
        const auto filter = read_properties(c, c.arg(1), word(c, 2));
        return subset(3, [&](const SetItem& i) { return has_properties(i, filter, false); });
    }
    case 13: { // GetMatchingFonts(property, axes, count, set)
        std::vector<SetItem::Property> filter;
        if (c.arg(1)) filter = read_properties(c, c.arg(1), 1);
        return best(4, filter, wanted(read_axes(c, c.arg(2), word(c, 3))));
    }
    case 14: { // GetFirstFontResources
        std::set<std::string> seen;
        return subset(1, [&](const SetItem& i) { return seen.insert(i.instance.id()).second; });
    }
    case 15: { // GetFilteredFonts(indices, count, set)
        put(c, 3, Va{});
        std::vector<SetItem> chosen;
        for (auto i : array<Word>(c, c.arg(1), word(c, 2))) {
            if (i >= items.size()) return invalid;
            chosen.push_back(items[i]);
        }
        return give(c, 3, host.make<FontSet>(*factory, std::move(chosen), false));
    }
    case 16: {
        const auto ranges = array<AxisRange>(c, c.arg(1), word(c, 2));
        return subset(4, [&](const SetItem& i) { return in_ranges(i, ranges, word(c, 3)); });
    }
    case 17: {
        const auto filter = read_properties(c, c.arg(1), word(c, 2));
        return subset(4, [&](const SetItem& i) { return has_properties(i, filter, word(c, 3)); });
    }
    case 18: case 19: { // GetFilteredFontIndices(filter, count, any, indices, capacity, actual)
        std::vector<AxisRange> ranges;
        std::vector<SetItem::Property> filter;
        if (slot == 18) ranges = array<AxisRange>(c, c.arg(1), word(c, 2));
        else filter = read_properties(c, c.arg(1), word(c, 2));
        std::vector<Word> found;
        for (std::size_t i = 0; i < items.size(); ++i)
            if (slot == 18 ? in_ranges(items[i], ranges, word(c, 3)) : has_properties(items[i], filter, word(c, 3)))
                found.push_back(Word(i));
        return fill(c, 4, word(c, 5), 6, found);
    }
    case 20: // GetFontAxisRanges(index, ranges, capacity, actual)
        if (word(c, 1) >= items.size()) return invalid;
        return fill(c, 2, word(c, 3), 4, axis_ranges(items[word(c, 1)]));
    case 21: {
        std::vector<AxisRange> all;
        for (const auto& item : items) for (const auto& r : axis_ranges(item)) {
            const auto it = std::ranges::find(all, r.tag, &AxisRange::tag);
            if (it == all.end()) all.push_back(r);
            else { it->low = std::min(it->low, r.low); it->high = std::max(it->high, r.high); }
        }
        return fill(c, 1, word(c, 2), 3, all);
    }
    case 23: case 24: {
        put(c, 2, Va{});
        if (word(c, 1) >= items.size()) return invalid;
        auto instance = items[word(c, 1)].instance;
        if (slot == 24) return give(c, 2, factory->face(c, std::move(instance)));
        if (!instance.file) instance.file = face_file(host, c, instance.face);
        return give(c, 2, make_resource(host, *factory, std::move(instance)));
    }
    case 25: return locality_local;
    case 26: return 0;
    case 27: { // GetFontSourceType: UNKNOWN, PER_MACHINE, ...
        if (word(c, 1) >= items.size()) return 0;
        return items[word(c, 1)].instance.file ? 0 : 1;
    }
    case 28: return 0;
    case 29: return text_out(c, 2, word(c, 3), u"");
    case 30: { // ConvertWeightStretchStyleToFontAxisValues(input, count, weight, stretch, style, size, output)
        auto axes = read_axes(c, c.arg(1), word(c, 2));
        const auto add = [&](Word name, float value) {
            if (std::ranges::find(axes, name, &Axis::tag) == axes.end()) axes.push_back({name, value});
        };
        add(weight_axis, float(word(c, 3)));
        add(width_axis, float(percent(word(c, 4))));
        add(slant_axis, word(c, 5) == 1 ? -20.f : 0.f);
        add(italic_axis, word(c, 5) == 2 ? 1.f : 0.f);
        float size;
        const auto raw = word(c, 6);
        std::memcpy(&size, &raw, 4);
        if (size > 0) add(size_axis, size);
        store(c, c.arg(7), axes);
        return axes.size();
    }
    case 31: { // GetMatchingFonts(family, axes, count, allowed simulations, set)
        std::vector<SetItem::Property> filter;
        if (c.arg(1)) filter.push_back({1, c.wide(c.arg(1), 512), u""});
        return best(5, filter, wanted(read_axes(c, c.arg(2), word(c, 3))));
    }
    default: return unsupported;
    }
}

namespace {

class FontSetBuilder final : public Object {
public:
    Ptr<Factory> factory;
    std::vector<SetItem> items;
    FontSetBuilder(Host& h, Factory& f) : Object(h, builder_class), factory(&f) {}

    void add_file(Call& c, Ptr<FontFile> file) {
        const auto count = file->usable(c).faces.size();
        for (std::size_t i = 0; i < count; ++i) {
            Instance instance{nullptr, file, unsigned(i), 0, {}};
            if (!file->contents(c).faces[i]) continue;
            instance.load(c);
            items.push_back({std::move(instance), {}});
        }
    }
    Va method(Call& c, unsigned, unsigned slot) override {
        switch (slot) {
        case 3: case 4: { // AddFontFaceReference(reference[, properties, count])
            Instance instance;
            if (auto* r = host.as<FaceReference>(c.arg(1))) instance = r->instance;
            else if (auto* f = host.as<FontFace>(c.arg(1))) instance = f->instance;
            else return invalid;
            instance.load(c);
            auto given = slot == 3 ? read_properties(c, c.arg(2), word(c, 3)) : std::vector<SetItem::Property>{};
            items.push_back({std::move(instance), std::move(given)});
            return ok;
        }
        case 5: {
            const auto more = host.get<FontSet>(c.arg(1)).items;
            items.insert(items.end(), more.begin(), more.end());
            return ok;
        }
        case 6: return give(c, 1, host.make<FontSet>(*factory, items, false));
        case 7:
            add_file(c, Ptr<FontFile>(&host.get<FontFile>(c.arg(1))));
            return ok;
        case 8: { // AddFont(file, index, simulations, axes, count, ranges, count, properties, count)
            Instance instance{nullptr, Ptr<FontFile>(&host.get<FontFile>(c.arg(1))), word(c, 2), word(c, 3),
                              read_axes(c, c.arg(4), word(c, 5))};
            instance.load(c);
            items.push_back({std::move(instance), read_properties(c, c.arg(8), word(c, 9))});
            return ok;
        }
        case 9:
            if (!c.arg(1)) return invalid;
            add_file(c, path_reference(host, c, c.wide(c.arg(1)), {}));
            return ok;
        default: return unsupported;
        }
    }
};

class FontResource final : public Object {
public:
    Pin<Factory> factory;
    Instance instance;
    DesignPtr design;
    FontResource(Host& h, Factory& f, Instance i)
        : Object(h, resource_class), factory(&f), instance(std::move(i)), design(instance.design()) {}
    Va method(Call& c, unsigned, unsigned slot) override {
        const auto& axes = design->variations;
        const auto fixed = [&] { return design->axis_values(0); };
        const auto name = [&](unsigned id) {
            Strings out;
            if (id < 0x7fff) out = design->strings(id);
            return out;
        };
        switch (slot) {
        case 3: return give(c, 1, instance.file);
        case 4: return instance.index;
        case 5: return axes.empty() ? fixed().size() : axes.size();
        case 6: {
            std::vector<Axis> values;
            for (const auto& v : axes) values.push_back({v.tag, v.normal});
            if (axes.empty()) values = fixed();
            if (word(c, 2) < values.size()) return insufficient;
            store(c, c.arg(1), values);
            return ok;
        }
        case 7: {
            std::vector<AxisRange> ranges;
            for (const auto& v : axes) ranges.push_back({v.tag, v.low, v.high});
            if (axes.empty()) for (const auto& a : fixed()) ranges.push_back({a.tag, a.value, a.value});
            if (word(c, 2) < ranges.size()) return insufficient;
            store(c, c.arg(1), ranges);
            return ok;
        }
        case 8: { // variable 1, hidden 2
            const auto i = word(c, 1);
            return i < axes.size() ? Word(axes[i].low != axes[i].high) | (axes[i].flags & 1 ? 2u : 0u) : 0;
        }
        case 9: return give_strings(host, c, 2, word(c, 1) < axes.size() ? name(axes[word(c, 1)].name) : Strings{});
        case 10: return 0;
        case 11:
            put_optional(c, 3, AxisRange{});
            put(c, 4, Va{});
            return invalid;
        case 12: return !axes.empty();
        case 13: case 14: {
            put(c, 4, Va{});
            auto wanted = instance;
            wanted.simulations = word(c, 1);
            wanted.axes = read_axes(c, c.arg(2), word(c, 3));
            if (slot == 13) return give(c, 4, factory->face(c, std::move(wanted)));
            return give(c, 4, host.make<FaceReference>(*factory, std::move(wanted)));
        }
        default: return unsupported;
        }
    }
};

} // namespace

Ptr<FontSet> system_set(Host& h, Factory& f) {
    if (f.set) return Ptr<FontSet>(f.set);
    return h.make<FontSet>(f, items_of(*f.system_collection(model_wws, false)->families), true);
}

Ptr<FontCollection> set_collection(Host& h, Call& c, Factory& f, const FontSet& set, Word model) {
    auto all = set.items;
    for (auto& i : all) i.instance.load(c);
    auto families = group(std::move(all), model);
    families->system = true; // what ConvertFontToLOGFONT reports of every set
    return h.make<FontCollection>(f, std::move(families), false);
}

// ----------------------------------------------------------------- factory

Ptr<FontFace> Factory::face(Call& c, Instance instance) {
    instance.load(c);
    if (!instance.axes.empty() && dwrite::design(instance.face)->variations.empty()) instance.axes.clear();
    auto key = face_key(host, instance);
    if (const auto it = faces.find(key); it != faces.end()) return Ptr<FontFace>(it->second);
    return host.make<FontFace>(*this, std::move(instance), std::move(key));
}

Ptr<FontCollection> Factory::system_collection(Word model, bool check) {
    auto& families = system[model];
    const bool stale = families && families->generation != fonts::generation();
    if (const auto it = collections.find(model); it != collections.end() && !(check && stale)) return Ptr<FontCollection>(it->second);
    if (!families || stale) families = system_families(model);
    auto made = host.make<FontCollection>(*this, families, true);
    collections[model] = made.get();
    return made;
}

bool Factory::registered(Va loader) const {
    return std::ranges::find(file_loaders, loader, &Com::get) != file_loaders.end();
}

Ptr<Object> make_set_builder(Host& h, Factory& f) { return h.make<FontSetBuilder>(f); }
Ptr<Object> make_resource(Host& h, Factory& f, Instance i) { return h.make<FontResource>(f, std::move(i)); }

std::vector<Axis> read_axes(Call& c, Va address, Word count) {
    if (count && !address) throw Failure{invalid};
    return array<Axis>(c, address, count);
}

Ptr<FontCollection> custom_collection(Host& h, Call& c, Factory& f, Va loader, Va key, Word size) {
    if (std::ranges::find(f.collection_loaders, loader, &Com::get) == f.collection_loaders.end()) throw Failure{invalid};
    Block out(h, 16);
    check(Com::invoke(c, loader, 3, {f.address, key, size, out}));
    Com files(h, c, out.read<Va>(), true);
    if (!files) throw Failure{failure};
    std::vector<SetItem> found;
    for (;;) {
        out.write(0, Va{});
        check(files.call(c, 3, {out}));
        if (!out.read<Word>()) break;
        out.write(0, Va{});
        const auto hr = Word(files.call(c, 4, {out}));
        if (hr & 0x80000000u) throw Failure{hr};
        auto* file = h.as<FontFile>(out.read<Va>());
        if (!file) throw Failure{failure};
        auto held = Ptr<FontFile>::adopt(file);
        std::size_t count = 0;
        try { count = held->contents(c).faces.size(); }
        catch (const Failure& error) { if (error.code != file_missing && error.code != file_denied) throw; }
        for (std::size_t i = 0; i < count; ++i) {
            Instance instance{nullptr, held, unsigned(i), 0, {}};
            if (!held->contents(c).faces[i]) continue;
            instance.load(c);
            found.push_back({std::move(instance), {}});
        }
    }
    return h.make<FontCollection>(f, group(std::move(found), model_wws), false);
}

} // namespace transmute::win64::dwrite
