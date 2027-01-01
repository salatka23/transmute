#include "win64/gui/d2d.hpp"

#include "win64/gui/d2d_core.hpp"
#include "win64/gui/dwrite_core.hpp"

#include <charconv>
#include <mutex>
#include <numbers>

namespace transmute::win64 {
namespace d2d {
namespace {

constexpr Name prefix = "D2D.";
struct TableInfo { Name tag; unsigned slots; };
constexpr TableInfo infos[]{
    {"Factory.", 28}, {"Device.", 12}, {"Target.", 57}, {"DC.", 58}, {"Window.", 60}, {"Offscreen.", 58}, {"Context.", 95}, {"Interop.", 5},
    {"Bitmap.", 16}, {"Solid.", 10}, {"Texture.", 18}, {"Linear.", 13}, {"Radial.", 17}, {"Stops.", 13}, {"Style.", 14}, {"Layer.", 5},
    {"Mesh.", 5}, {"Triangles.", 5}, {"State.", 10}, {"Shape.", 18}, {"Group.", 20}, {"Path.", 22}, {"Transformed.", 19}, {"Sink.", 15},
    {"Realization.", 4}, {"Image.", 18}};
static_assert(std::size(infos) == table_count);

constexpr Guid factory_id{0x06152247, 0x6f50, 0x465a, {0x92, 0x45, 0x11, 0x8b, 0xfd, 0x3b, 0x60, 0x07}};
constexpr Guid factory1_id{0xbb12d362, 0xdaee, 0x4b9a, {0xaa, 0x1d, 0x14, 0xba, 0x40, 0x1c, 0xfa, 0x1f}};
constexpr Guid factory2_id{0x94f81a73, 0x9212, 0x4376, {0x9c, 0x58, 0xb1, 0x6a, 0x3a, 0x0d, 0x39, 0x92}};

} // namespace

Word release(Object& object) {
    if (--object.refs) return object.refs;
    object.engine.detach(object);
    delete &object;
    return 0;
}

Engine::~Engine() {
    // What the program never released ends with the process.
    for (const auto& [address, entry] : objects) if (!entry.face) vm.release(address);
    for (const auto table : tables) if (table) vm.release(table);
}

void Engine::attach(Object& object) {
    std::vector<Va> block;
    for (const auto face : object.faces) {
        if (!tables[face]) {
            require(bool(service), unsupported);
            std::vector<Va> methods;
            for (unsigned i = 0; i < infos[face].slots; ++i)
                methods.push_back(service(std::string(prefix) + std::string(infos[face].tag) + std::to_string(i)));
            const auto at = vm.allocate(methods.size() * 8);
            require(at != 0, no_memory);
            memory.write(at, methods.data(), methods.size() * 8);
            tables[face] = at;
        }
        block.push_back(tables[face]);
    }
    object.address = vm.allocate(std::max<std::size_t>(block.size() * 8, 16));
    require(object.address != 0, no_memory);
    memory.write(object.address, block.data(), block.size() * 8);
    for (unsigned i = 0; i < block.size(); ++i) objects[object.address + i * 8] = {&object, i};
}

void Engine::detach(Object& object) {
    for (unsigned i = 0; i < object.faces.size(); ++i) objects.erase(object.address + i * 8);
    vm.release(object.address);
}

void Engine::drain(Call& c) {
    while (!dropped.empty()) {
        const auto object = dropped.back();
        dropped.pop_back();
        invoke(c, object, 2);
    }
}

Va Engine::user(Call& c, Name name, std::initializer_list<Va> args) {
    Call nested(c, std::span<const Va>(args.begin(), args.size()));
    return gui.dispatch(name, nested).value_or(0);
}

Va invoke(Call& c, Va object, unsigned slot, std::initializer_list<Va> args) {
    require(object != 0, bad_pointer);
    std::vector<Va> all{object};
    all.insert(all.end(), args.begin(), args.end());
    return c.callback(c.memory.read<Va>(c.memory.read<Va>(object) + slot * 8), all);
}

Va Foreign::query(Call& c, Engine& e, Va object, const Guid& id, Word& code) {
    Scratch memory(e.vm, 32);
    c.memory.write(memory.at, id);
    c.memory.write(memory.at + 16, Va{});
    code = Word(invoke(c, object, 0, {memory.at, memory.at + 16}));
    const auto out = code < 0x80000000u ? c.memory.read<Va>(memory.at + 16) : 0;
    if (!out && code < 0x80000000u) code = no_interface;
    return out;
}

Word Engine::create_factory(Call& c) {
    put(c, 3, Va{});
    const auto options = d2d::maybe<Word>(c, 2);
    require(Word(c.arg(0)) <= 1 && (!options || *options <= 3));
    auto factory = make<Factory>(Word(c.arg(0)));
    if (factory->face(read<Guid>(c, 1)) < 0) return no_interface;
    return give(c, 3, std::move(factory));
}

int Factory::face(const Guid& id) const { return id == unknown_id || id == factory_id || id == factory1_id || id == factory2_id ? 0 : -1; }

Va Factory::call(Call& c, Table, Word slot) {
    const Ref<Factory> self(this);
    switch (slot) {
    case 3: return 0;              // ReloadSystemMetrics, the desktop is fixed
    case 4:
        put(c, 1, 96.f);
        put(c, 2, 96.f);
        return 0;
    case 5: case 6: case 7: case 8: case 9: case 10: return make_geometry(c, engine, self, slot);
    case 19: return make_geometry(c, engine, self, 10);
    case 11: case 18:
        put(c, 4, Va{});
        return give(c, 4, make_style(c, engine, self, slot == 18));
    case 12: case 20: {
        put(c, 3, Va{});
        auto block = engine.make<StateBlock>(self);
        if (c.arg(1)) c.memory.read(c.arg(1), &block->state, slot == 12 ? 48 : 56);
        if (c.arg(2)) invoke(c, block->text = c.arg(2), 1);
        return give(c, 3, std::move(block));
    }
    case 13: case 14: case 15: case 16: return make_target(c, engine, self, slot);
    case 17: case 27: return make_device(c, engine, self, c.arg(1), 2);
    case 21: put(c, 2, Va{}); return unimplemented;
    case 24: return no_effect;     // UnregisterEffect
    case 25:                       // GetRegisteredEffects: none
        if (c.arg(3)) put(c, 3, Word{});
        if (c.arg(4)) put(c, 4, Word{});
        return 0;
    case 26: put(c, 2, Va{}); return no_effect;
    default: return unimplemented;
    }
}

namespace {

// ---- Flat functions

constexpr Name exports[]{"D2D1CreateFactory", "D2D1MakeRotateMatrix", "D2D1MakeSkewMatrix", "D2D1IsMatrixInvertible", "D2D1InvertMatrix",
                         "D2D1ConvertColorSpace", "D2D1CreateDevice", "D2D1CreateDeviceContext", "D2D1SinCos", "D2D1Tan", "D2D1Vec3Length",
                         "D2D1ComputeMaximumScaleFactor"};

bool invert(Matrix& m) {
    const float d = m.xx * m.yy - m.xy * m.yx;
    if (!d) return false;
    m = {m.yy / d, -m.xy / d, -m.yx / d, m.xx / d, (m.yx * m.y - m.yy * m.x) / d, (m.xy * m.x - m.xx * m.y) / d};
    return true;
}

Va flat(Engine& e, Name name, Call& c) {
    constexpr double turn = std::numbers::pi / 180;
    if (name == "D2D1CreateFactory") return e.create_factory(c);
    if (name == "D2D1MakeRotateMatrix") {
        const auto p = std::bit_cast<Pair>(c.arg(1));
        const auto a = c.fp<float>(0) * turn;
        const auto s = float(std::sin(a)), k = float(std::cos(a));
        put(c, 2, Matrix{k, s, -s, k, p.x - k * p.x + s * p.y, p.y - k * p.y - s * p.x});
        return 0;
    }
    if (name == "D2D1MakeSkewMatrix") {
        const auto p = std::bit_cast<Pair>(c.arg(2));
        const auto x = float(std::tan(c.fp<float>(0) * turn)), y = float(std::tan(c.fp<float>(1) * turn));
        put(c, 3, Matrix{1, y, x, 1, -x * p.y, -y * p.x});
        return 0;
    }
    if (name == "D2D1IsMatrixInvertible") { auto m = read<Matrix>(c, 0); return invert(m); }
    if (name == "D2D1InvertMatrix") {
        auto m = read<Matrix>(c, 0);
        if (!invert(m)) return 0;
        put(c, 0, m);
        return 1;
    }
    if (name == "D2D1SinCos") {
        const auto a = c.fp<float>(0);
        put(c, 1, std::sin(a));
        put(c, 2, std::cos(a));
        return 0;
    }
    if (name == "D2D1Tan") { c.return_float(std::tan(c.fp<float>(0))); return 0; }
    if (name == "D2D1Vec3Length") {
        const auto x = c.fp<float>(0), y = c.fp<float>(1), z = c.fp<float>(2);
        c.return_float(std::sqrt(x * x + y * y + z * z));
        return 0;
    }
    if (name == "D2D1ComputeMaximumScaleFactor") {
        // The larger singular value.
        const auto m = read<Matrix>(c, 0);
        const double p = std::hypot(m.xx + m.yy, m.xy - m.yx), q = std::hypot(m.xx - m.yy, m.xy + m.yx);
        c.return_float(float((p + q) / 2));
        return 0;
    }
    if (name == "D2D1ConvertColorSpace") {
        // The result comes first, as for every record returned.
        const auto from = Word(c.arg(1)), to = Word(c.arg(2));
        auto v = read<Color>(c, 3);
        const auto each = [&](auto&& f) { v.r = f(v.r); v.g = f(v.g); v.b = f(v.b); };
        if (!from || !to) v = {0, 0, 0, 0};
        else if (from == 1 && to == 2) each([](float x) { return x <= 0 ? 0 : x >= 1 ? 1 : x <= .04045f ? x / 12.92f : std::pow((x + .055f) / 1.055f, 2.4f); });
        else if (from == 2 && to == 1) each([](float x) { return x <= 0 ? 0 : x >= 1 ? 1 : x <= .0031308f ? x * 12.92f : 1.055f * std::pow(x, 1 / 2.4f) - .055f; });
        put(c, 0, v);
        return c.arg(0);
    }
    // D2D1CreateDevice and D2D1CreateDeviceContext make their own factory.
    // D2D1_CREATION_PROPERTIES: threading mode, debug level, options.
    const auto props = maybe<std::array<Word, 3>>(c, 1).value_or(std::array<Word, 3>{});
    require(props[0] <= 1 && props[1] <= 3 && props[2] <= 1);
    put(c, 2, Va{});
    require(c.arg(0) != 0);
    auto factory = e.make<Factory>(props[0]);
    return name == "D2D1CreateDevice" ? make_device(c, e, std::move(factory), c.arg(0), 2)
                                      : make_surface_context(c, e, std::move(factory), c.arg(0), {}, {}, 2);
}

Va method(Engine& e, Name name, Call& c) {
    const auto it = e.objects.find(c.arg(0));
    require(it != e.objects.end());
    auto& object = *it->second.object;
    const auto face = it->second.face;
    const auto table = object.faces[face];
    name.remove_prefix(prefix.size());
    require(name.starts_with(infos[table].tag));
    name.remove_prefix(infos[table].tag.size());
    Word slot{};
    const auto parsed = std::from_chars(name.data(), name.data() + name.size(), slot);
    require(parsed.ec == std::errc{} && slot < infos[table].slots);
    if (!slot) {
        put(c, 2, Va{});
        const auto found = object.face(read<Guid>(c, 1));
        if (found < 0) return no_interface;
        put(c, 2, object.address + Va(found) * 8);
        ++object.refs;
        return 0;
    }
    if (slot == 1) return ++object.refs;
    if (slot == 2) return release(object);
    const Ref<Object> held(&object); // the program may drop it from a callback
    if (auto* resource = dynamic_cast<Resource*>(&object); resource && slot == 3 && table != InteropTable) return give(c, 1, resource->factory);
    return object.call(c, table, slot);
}

} // namespace
} // namespace d2d

struct Direct2D::Impl {
    d2d::Engine engine;
    mutable std::mutex mutex;
    Impl(Memory& m, VirtualMemory& v, Gui& g, DirectWrite& t) : engine(m, v, g, t) {}
};

Direct2D::Direct2D(Memory& memory, VirtualMemory& vm, Gui& gui, DirectWrite& text)
    : memory_(memory), vm_(vm), gui_(gui), text_(text) {}
Direct2D::~Direct2D() = default;

Direct2D::Impl& Direct2D::ensure_impl() {
    if (auto* p = impl_ptr_.load(std::memory_order_acquire)) return *p;
    std::lock_guard lock(init_mutex_);
    if (!impl_) {
        auto made = std::make_unique<Impl>(memory_, vm_, gui_, text_);
        made->engine.service = service_;
        impl_ptr_.store(made.get(), std::memory_order_release);
        impl_ = std::move(made);
    }
    return *impl_;
}

void Direct2D::bind(RegisterService service) {
    std::lock_guard init_lock(init_mutex_);
    service_ = std::move(service);
    if (impl_) {
        std::lock_guard lock(impl_->mutex);
        impl_->engine.service = service_;
    }
}

bool Direct2D::supports(std::string_view name) { return std::ranges::find(d2d::exports, name) != std::end(d2d::exports); }

std::optional<Va> Direct2D::dispatch(std::string_view name, Call& c) {
    const bool method = name.starts_with(d2d::prefix);
    if (!method && !supports(name)) return {};
    auto& impl = ensure_impl();
    dwrite::Hold lock(impl.mutex); // released while the program is called
    auto& engine = impl.engine;
    Va result;
    try { result = method ? d2d::method(engine, name, c) : d2d::flat(engine, name, c); }
    catch (const d2d::Failure& e) { result = e.code; }
    catch (const MemoryFault&) { result = d2d::bad_pointer; }
    catch (const std::bad_alloc&) { result = d2d::no_memory; }
    engine.drain(c);
    return result;
}

Va Direct2D::live_objects() const {
    auto* p = impl_ptr_.load(std::memory_order_acquire);
    if (!p) return 0;
    std::lock_guard lock(p->mutex);
    Va count{};
    for (const auto& [address, entry] : p->engine.objects) count += !entry.face;
    return count;
}

} // namespace transmute::win64
