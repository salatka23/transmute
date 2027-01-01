#include "win64/gui/dwrite.hpp"

#include "win64/gui/dwrite_render.hpp"

#include <algorithm>

namespace transmute::win64 {
namespace dwrite {
namespace {

constexpr Facet factory_facets[]{{"Factory", 57}};
constexpr Interface factory_ids[]{{iid::factory, 0}, {iid::factory1, 0}, {iid::factory2, 0}, {iid::factory3, 0},
                                  {iid::factory4, 0}, {iid::factory5, 0}, {iid::factory6, 0}, {iid::factory7, 0}};
constexpr Class factory_class{factory_facets, factory_ids};

Word enroll(Host& h, Call& c, std::vector<Com>& list) {
    if (!c.arg(1)) return invalid;
    const auto& store = *h.store; // the built-in loaders are always there
    if (std::ranges::find(list, c.arg(1), &Com::get) != list.end() || (store.local && store.local->address == c.arg(1)) ||
        (store.resources && store.resources->address == c.arg(1))) return already_registered;
    list.push_back(Com(h, c, c.arg(1)));
    return ok;
}
Word retire(Call& c, std::vector<Com>& list) {
    const auto it = std::ranges::find(list, c.arg(1), &Com::get);
    if (it == list.end()) return invalid;
    list.erase(it);
    return ok;
}

std::u16string text(Call& c, unsigned i, unsigned limit) {
    if (!c.arg(i)) throw Failure{invalid};
    return c.wide(c.arg(i), limit);
}

std::optional<std::uint64_t> write_time(Call& c) {
    if (!c.arg(2)) return {};
    return c.memory.read<std::uint64_t>(c.arg(2));
}

// DWRITE_FONT_FACE_TYPE against what the file holds.
Word suits(Word type, const Contents& file) {
    if (type == 6) return ok;
    if (type >= 3 && type <= 5) return invalid;
    if (type == 7) return 0x88985009u;
    return type == file.face_type ? ok : bad_format;
}

} // namespace

Factory::Factory(Host& h, bool s) : Object(h, factory_class), shared(s) {}
Factory::~Factory() = default;

Va Factory::method(Call& c, unsigned, unsigned slot) {
    auto& h = host;
    switch (slot) {
    case 3: put(c, 1, Va{}); return give(c, 1, system_collection(model_wws, word(c, 2) != 0));
    case 4: put(c, 4, Va{}); return give(c, 4, custom_collection(h, c, *this, c.arg(1), c.arg(2), word(c, 3)));
    case 5: return enroll(h, c, collection_loaders);
    case 6: return retire(c, collection_loaders);
    case 7: { // CreateFontFileReference(path, write time, out)
        put(c, 3, Va{});
        const auto path = text(c, 1, 32768);
        return give(c, 3, path_reference(h, c, path, write_time(c)));
    }
    case 8: { // CreateCustomFontFileReference(key, size, loader, out)
        put(c, 4, Va{});
        const auto loader = c.arg(3);
        if (!loader || (!registered(loader) && loader != local_loader(h).address)) return invalid;
        return give(c, 4, file_reference(h, c, loader, array<Byte>(c, c.arg(1), word(c, 2))));
    }
    case 9: { // CreateFontFace(type, count, files, index, simulations, out)
        put(c, 6, Va{});
        const auto type = word(c, 1), simulations = word(c, 5);
        if (word(c, 2) != 1 || !c.arg(3) || simulations > 3 || (type >= 3 && type <= 5)) return invalid;
        Instance instance{nullptr, Ptr<FontFile>(&h.get<FontFile>(c.memory.read<Va>(c.arg(3)))), word(c, 4), simulations, {}};
        if (const auto hr = suits(type, instance.file->usable(c))) return hr;
        return give(c, 6, face(c, std::move(instance)));
    }
    case 10: case 11: case 12: case 25: case 29: case 32: return create_rendering_params(h, c, slot);
    case 13: return enroll(h, c, file_loaders);
    case 14: return retire(c, file_loaders);
    case 15: { // CreateTextFormat(family, collection, weight, style, stretch, size, locale, out)
        put(c, 8, Va{});
        Settings s;
        s.family = text(c, 1, 4096);
        s.collection = share(h, c, c.arg(2));
        s.weight = word(c, 3);
        s.style = word(c, 4);
        s.stretch = word(c, 5);
        s.size = real(c, 6);
        s.locale = text(c, 7, 4096);
        return give(c, 8, create_format(h, c, *this, std::move(s)));
    }
    case 54: { // CreateTextFormat(family, collection, axes, count, size, locale, out)
        put(c, 7, Va{});
        Settings s;
        s.model = model_typographic;
        s.family = text(c, 1, 4096);
        s.collection = share(h, c, c.arg(2));
        s.axes = read_axes(c, c.arg(3), word(c, 4));
        for (const auto& a : s.axes) {
            if (a.tag == weight_axis) s.weight = Word(std::clamp(a.value, 1.0f, 999.0f));
            if (a.tag == italic_axis && a.value > 0) s.style = 2;
            if (a.tag == slant_axis && a.value < 0 && !s.style) s.style = 1;
        }
        s.size = real(c, 5);
        s.locale = text(c, 6, 4096);
        return give(c, 7, create_format(h, c, *this, std::move(s)));
    }
    case 16: return give(c, 1, h.make<Typography>());
    case 17: put(c, 1, Va{}); return give(c, 1, gdi_interop(h, *this));
    case 18: // CreateTextLayout(text, length, format, width, height, out)
        put(c, 6, Va{});
        return give(c, 6, create_layout(h, c, *this, c.arg(1), word(c, 2), c.arg(3), real(c, 4), real(c, 5), {}));
    case 19: { // CreateGdiCompatibleTextLayout(..., pixels per DIP, transform, natural, out)
        put(c, 9, Va{});
        TextLayout::Gdi gdi{true, word(c, 8) != 0, real(c, 6), {}};
        if (!(gdi.pixels > 0)) gdi.pixels = 1; // Windows accepts any value here
        if (c.arg(7)) gdi.transform = c.memory.read<Matrix>(c.arg(7));
        return give(c, 9, create_layout(h, c, *this, c.arg(1), word(c, 2), c.arg(3), real(c, 4), real(c, 5), gdi));
    }
    case 20: put(c, 2, Va{}); return give(c, 2, make_ellipsis(h, c, *this, c.arg(1)));
    case 21: return give(c, 1, make_analyzer(h));
    case 22: return create_number_substitution(h, c);
    case 23: case 30: case 31: return create_analysis(h, c, slot);
    case 24: { // GetEudcFontCollection: no private characters are installed
        if (auto it = collections.find(private_use); it != collections.end()) return give(c, 1, Ptr<FontCollection>(it->second));
        auto none = std::make_shared<Families>();
        none->model = private_use;
        auto made = h.make<FontCollection>(*this, std::move(none), true);
        collections[private_use] = made.get();
        return give(c, 1, std::move(made));
    }
    case 26: return give(c, 1, system_fallback(h, *this));
    case 27: return give(c, 1, make_fallback_builder(h, *this));
    case 28: case 40: return translate_color(h, c, slot);
    case 33: case 34: { // CreateFontFaceReference(file or path, [write time,] index, simulations, out)
        auto* file = h.as<FontFile>(c.arg(1));
        const unsigned at = file ? 2 : 3;
        put(c, at + 2, Va{});
        if (word(c, at + 1) > 3) return invalid;
        auto held = file ? Ptr<FontFile>(file)
                         : path_reference(h, c, text(c, 1, 32768), write_time(c));
        return give(c, at + 2, h.make<FaceReference>(*this, Instance{nullptr, std::move(held), word(c, at), word(c, at + 1), {}}));
    }
    case 35: return give(c, 1, system_set(h, *this));
    case 50: case 55: return give(c, 2, system_set(h, *this));
    case 36: case 43: case 53: return give(c, 1, make_set_builder(h, *this));
    case 37: case 52: { // CreateFontCollectionFromFontSet(set, [model,] out)
        const unsigned out = slot == 37 ? 2 : 3;
        put(c, out, Va{});
        if (slot == 52 && word(c, 2) > 1) return invalid;
        return give(c, out, set_collection(h, c, *this, h.get<FontSet>(c.arg(1)), slot == 37 ? Word(model_wws) : word(c, 2)));
    }
    case 38: put(c, 2, Va{}); return give(c, 2, system_collection(model_wws, word(c, 3) != 0));
    case 51: case 56:
        put(c, 3, Va{});
        return word(c, 2) > 1 ? Va(invalid) : give(c, 3, system_collection(word(c, 2), false));
    case 39: put(c, 1, Va{}); return give(c, 1, download_queue(h, *this));
    case 41: return compute_origins(h, c, false);
    case 42: return compute_origins(h, c, true);
    case 44: return give(c, 1, make_memory_loader(h));
    case 45: put(c, 3, Va{}); return unsupported; // CreateHttpFontFileLoader: no remote fonts
    case 46: { // AnalyzeContainerType(data, size)
        if (word(c, 2) < 4 || !c.arg(1)) return 0;
        const auto mark = c.memory.read<Word>(c.arg(1));
        return mark == 0x46464f77 ? 1 : mark == 0x32464f77 ? 2 : 0;
    }
    case 47: put(c, 4, Va{}); return 0x88985009u; // UnpackFontFile
    case 48: { // CreateFontFaceReference(file, index, simulations, axes, count, out)
        put(c, 6, Va{});
        if (word(c, 3) > 3) return invalid;
        return give(c, 6, h.make<FaceReference>(*this, Instance{nullptr, Ptr<FontFile>(&h.get<FontFile>(c.arg(1))), word(c, 2),
                                                                word(c, 3), read_axes(c, c.arg(4), word(c, 5))}));
    }
    case 49: { // CreateFontResource(file, index, out)
        put(c, 3, Va{});
        Instance instance{nullptr, Ptr<FontFile>(&h.get<FontFile>(c.arg(1))), word(c, 2), 0, {}};
        instance.load(c);
        return give(c, 3, make_resource(h, *this, std::move(instance)));
    }
    default: return unsupported;
    }
}

} // namespace dwrite

using namespace dwrite;

struct DirectWrite::Impl {
    mutable std::mutex mutex;
    Host host;

    Impl(Memory& m, VirtualMemory& v) : host(m, v) { host.store = std::make_shared<Store>(); }

    Word factory(Call& c) { // DWriteCreateFactory(type, id, out)
        put(c, 2, Va{});
        if (!c.arg(1)) return bad_pointer;
        const auto id = c.memory.read<Guid>(c.arg(1));
        if (id != unknown_id && std::ranges::find(factory_ids, id, &Interface::id) == std::end(factory_ids)) return no_interface;
        if (word(c, 0)) return give(c, 2, host.make<Factory>(false));
        auto& shared = host.store->shared;
        if (shared) return give(c, 2, Ptr<Factory>(shared.get()));
        auto made = host.make<Factory>(true);
        shared = Pin<Factory>(made.get());
        return give(c, 2, std::move(made));
    }

    // Runs a service body with every failure as an HRESULT.
    template<class F> Va guarded(Call& c, F&& body) {
        Hold lock(mutex);
        Va result;
        try { result = body(); }
        catch (const Failure& error) { result = error.code; }
        catch (const MemoryFault&) { result = bad_pointer; }
        catch (const std::bad_alloc&) { result = no_memory; }
        host.drain(c);
        return result;
    }

    // What a recorder holds, as coverage in device pixels.
    template<class F> Drawing record(Call& c, const View& view, F&& body) {
        Drawing out;
        out.error = Word(guarded(c, [&]() -> Va {
            const auto& w = view.world;
            const Matrix world{w[0], w[1], w[2], w[3], w[4], w[5]};
            auto recorder = host.make<Recorder>(view.snap, world, 1.0f);
            check(body(*recorder, out));
            for (const auto& item : recorder->items) {
                auto raster = rasterize(item.runs, item.bars, world, view.aliased);
                if (raster.width > 0)
                    out.layers.push_back({item.effect.get(), raster.x, raster.y, raster.width, raster.height, std::move(raster.coverage)});
            }
            return ok;
        }));
        return out;
    }
    static Word paint(Call& c, TextLayout& layout, Recorder& to, const View& view, Drawing& out) {
        out.width = layout.max_width;
        out.height = layout.max_height;
        return layout.draw(c, 0, to.address, {view.x, view.y});
    }
};

DirectWrite::DirectWrite(Memory& memory, VirtualMemory& vm) : memory_(memory), vm_(vm) {}
DirectWrite::~DirectWrite() = default;

DirectWrite::Impl& DirectWrite::ensure_impl() {
    if (auto* p = impl_ptr_.load(std::memory_order_acquire)) return *p;
    std::lock_guard lock(init_mutex_);
    if (!impl_) {
        auto made = std::make_unique<Impl>(memory_, vm_);
        made->host.service = service_;
        made->host.services = system_;
        impl_ptr_.store(made.get(), std::memory_order_release);
        impl_ = std::move(made);
    }
    return *impl_;
}

void DirectWrite::bind(RegisterService service, SystemCall system) {
    std::lock_guard lock(init_mutex_);
    service_ = std::move(service);
    system_ = std::move(system);
    if (impl_) {
        std::lock_guard guard(impl_->mutex);
        impl_->host.service = service_;
        impl_->host.services = system_;
    }
}

bool DirectWrite::supports(std::string_view name) { return name == "DWriteCreateFactory"; }

std::optional<Va> DirectWrite::dispatch(std::string_view name, Call& c) {
    if (!supports(name) && !name.starts_with("DWrite.")) return {};
    auto& impl = ensure_impl();
    return impl.guarded(c, [&]() -> Va { return supports(name) ? impl.factory(c) : impl.host.dispatch(name, c); });
}

Va DirectWrite::live_objects() const {
    auto* p = impl_ptr_.load(std::memory_order_acquire);
    if (!p) return 0;
    std::lock_guard lock(p->mutex);
    Va count = 0;
    for (const auto& [address, entry] : p->host.objects) count += !entry.facet && entry.object->refs;
    return count;
}

DirectWrite::Drawing DirectWrite::draw_layout(Call& c, Va layout, const View& view) {
    auto& impl = ensure_impl();
    return impl.record(c, view, [&](Recorder& to, Drawing& out) {
        const Pin<TextLayout> held(&impl.host.get<TextLayout>(layout));
        return Impl::paint(c, *held, to, view, out);
    });
}

DirectWrite::Drawing DirectWrite::draw_text(Call& c, Va text, std::uint32_t length, Va format, float width, float height,
                                            std::uint32_t measuring, const View& view) {
    auto& impl = ensure_impl();
    return impl.record(c, view, [&](Recorder& to, Drawing& out) {
        auto& h = impl.host;
        Factory* factory = nullptr;
        if (auto* own = h.as<TextFormat>(format)) factory = own->factory.get();
        else if (auto* other = h.as<TextLayout>(format)) factory = other->factory.get();
        else throw Failure{invalid};
        const float pixels = std::max(1.0f, std::fabs(view.world[3]));
        const auto layout = create_layout(h, c, *factory, text, length, format, std::max(0.0f, width), std::max(0.0f, height),
                                          {measuring != 0, measuring == 2, measuring ? pixels : 1.0f, {}});
        return Impl::paint(c, *layout, to, view, out);
    });
}

DirectWrite::Drawing DirectWrite::draw_run(Call& c, Va run, const View& view) {
    auto& impl = ensure_impl();
    return impl.record(c, view, [&](Recorder& to, Drawing&) {
        to.run(c, read_run(impl.host, c, run, {view.x, view.y}), 0);
        return ok;
    });
}

} // namespace transmute::win64
