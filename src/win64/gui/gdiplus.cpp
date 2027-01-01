#include "win64/runtime/core_foundation.hpp"
#include "win64/gui/gdiplus_engine.hpp"

#include "win64/runtime/com_file.hpp"
#include "win64/runtime/files.hpp"

#include <algorithm>

// Startup, dispatch, and what the topics of the flat API share.
namespace transmute::win64 {

namespace gdip {

Va Engine::add_family(std::shared_ptr<Family> family) {
    auto& entry = families[family.get()];
    if (!entry.uses) entry.handle = add(family);
    ++entry.uses;
    return entry.handle;
}

constexpr std::size_t file_limit = std::size_t(1) << 30;

// Reads the rest of a stream through its own Read, which may be guest code.
std::vector<Byte> Engine::read_stream(Call& c, Va stream) {
    require(stream != 0);
    constexpr Va chunk = 65536;
    const Scratch buffer(vm, chunk + 8);
    const auto read = memory.read<Va>(memory.read<Va>(stream) + 3 * sizeof(Va));
    std::vector<Byte> data;
    for (;;) {
        memory.write<Word>(buffer.at, 0);
        const std::array<Va, 4> args{stream, buffer.at + 8, chunk, buffer.at};
        const auto hr = Word(c.callback(read, args));
        require(!(hr >> 31), Win32Error);
        const auto count = memory.read<Word>(buffer.at);
        require(count <= chunk && data.size() + count <= file_limit, OutOfMemory);
        const auto start = data.size();
        data.resize(start + count);
        if (count) memory.read(buffer.at + 8, data.data() + start, count);
        if (!count || hr == 1) return data;
    }
}

void Engine::write_stream(Call& c, Va stream, std::span<const Byte> data) {
    require(stream != 0);
    constexpr std::size_t chunk = 65536;
    const auto write = memory.read<Va>(memory.read<Va>(stream) + 4 * sizeof(Va));
    const Scratch buffer(vm, chunk + 8);
    while (!data.empty()) {
        const auto n = std::min(chunk, data.size());
        memory.write(buffer.at + 8, data.data(), n);
        memory.write<Word>(buffer.at, 0);
        const std::array<Va, 4> args{stream, buffer.at + 8, n, buffer.at};
        const auto hr = Word(c.callback(write, args));
        const auto wrote = memory.read<Word>(buffer.at);
        require(!(hr >> 31) && wrote && wrote <= n, Win32Error);
        data = data.subspan(wrote);
    }
}

std::vector<Byte> Engine::read_file(Call& c, Va name) {
    try {
        auto file = files.open(stream_files::name(c, name), stream_files::read, 1, 3);
        const auto size = file->size();
        require(size <= file_limit, OutOfMemory);
        std::vector<Byte> data(size);
        for (std::size_t done = 0; done < size;) {
            const auto n = file->read_at(data.data() + done, std::min<std::size_t>(size - done, 65536), done);
            require(n != 0, Win32Error);
            done += n;
        }
        return data;
    } catch (const FileError& error) {
        c.error(error.code);
        throw Failure{error.code == 2 || error.code == 3 ? FileNotFound : Win32Error};
    }
}

void Engine::write_file(Call& c, std::u16string_view name, std::span<const Byte> data) {
    const Scratch text(vm, (name.size() + 1) * 2);
    memory.write(text.at, name.data(), name.size() * 2);
    memory.write<char16_t>(text.at + name.size() * 2, 0);
    try {
        auto file = files.open(stream_files::name(c, text.at), stream_files::write, 0, 2); // CREATE_ALWAYS
        for (std::size_t done = 0; done < data.size();) {
            const auto n = file->write_at(data.data() + done, data.size() - done, done);
            require(n != 0, Win32Error);
            done += n;
        }
    } catch (const FileError& error) {
        c.error(error.code);
        throw Failure{error.code == 5 ? AccessDenied : Win32Error};
    }
}

Engine::Raster Engine::read_hbitmap(Call& c, Va bitmap) {
    struct Record { int type, width, height, stride; Short planes, depth; Word pad; Va bits; };
    const Scratch scratch(vm, 64);
    require(gdi(c, "GetObjectW", {bitmap, sizeof(Record), scratch.at}) >= sizeof(Record) - 8);
    const auto info = memory.read<Record>(scratch.at);
    check_size(info.width, info.height);
    Raster out{info.width, info.height, info.depth, std::vector<Word>(std::size_t(info.width) * std::size_t(info.height))};
    memory.write(scratch.at, DibHeader{40, info.width, -info.height, 1, 32, 0, 0, 0, 0, 0, 0});
    const Scratch bits(vm, out.pixels.size() * 4);
    const auto dc = gdi(c, "CreateCompatibleDC", {0});
    const auto lines = dc ? gdi(c, "GetDIBits", {dc, bitmap, 0, Va(info.height), bits.at, scratch.at, 0}) : 0;
    if (dc) gdi(c, "DeleteDC", {dc});
    require(lines != 0, Win32Error);
    memory.read(bits.at, out.pixels.data(), out.pixels.size() * 4);
    return out;
}

std::vector<PointF> Args::points(unsigned i, int count, bool whole) const {
    require(count >= 0);
    if (!whole) return list<PointF>(at(i), std::size_t(count));
    std::vector<PointF> out;
    for (const auto p : list<PointI>(at(i), std::size_t(count))) out.push_back({float(p.x), float(p.y)});
    return out;
}

std::vector<RectF> Args::rects(unsigned i, int count, bool whole) const {
    require(count >= 0);
    if (!whole) return list<RectF>(at(i), std::size_t(count));
    std::vector<RectF> out;
    for (const auto r : list<RectI>(at(i), std::size_t(count))) out.push_back({float(r.x), float(r.y), float(r.w), float(r.h)});
    return out;
}

RectF Args::rect_at(unsigned i, bool whole) const { return rects(i, 1, whole)[0]; }

void Args::put_points(Va to, std::span<const PointF> list, bool whole) const {
    if (!whole) return put_list(to, list);
    std::vector<PointI> out;
    for (const auto p : list) out.push_back({int(std::lround(p.x)), int(std::lround(p.y))});
    put_list(to, std::span<const PointI>(out));
}

namespace {

Va startup(Args& a) {
    a.need({0, 1});
    struct Input { Word version, pad; Va callback; Word suppress_thread, suppress_codecs; };
    const auto input = a.m.read<Input>(a.at(1));
    if (input.version < 1 || input.version > 2) return UnsupportedGdiplusVersion;
    if (input.suppress_thread) {
        a.need({2});
        if (!a.e.hook && a.e.service) {
            a.e.hook = a.e.service("GdiplusNotificationHook");
            a.e.unhook = a.e.service("GdiplusNotificationUnhook");
        }
        a.m.write<Va>(a.at(2), a.e.hook);
        a.m.write<Va>(a.at(2) + 8, a.e.unhook);
    }
    const Va token = 0x6764690000ull + ++a.e.last_token;
    a.e.tokens.insert(token);
    return a.put<Va>(0, token);
}

template<bool whole, bool vector> Va transform_points(Args& a) {
    const auto matrix = a.object<MatrixObject>(0);
    require(a.i32(2) > 0);
    auto m = matrix->m;
    if (vector) m.tx = m.ty = 0;
    auto list = a.points(1, a.i32(2), whole);
    for (auto& p : list) { const auto q = apply(p, m); p = {float(q.x), float(q.y)}; }
    a.put_points(a.at(1), list, whole);
    return Ok;
}

template<bool whole> Va matrix_from_rect(Args& a) {
    a.need({0, 1, 2});
    const auto r = a.rect_at(0, whole);
    const auto p = a.points(1, 3, whole);
    require(r.w != 0 && r.h != 0);
    Transform m{(p[1].x - p[0].x) / r.w, (p[1].y - p[0].y) / r.w, (p[2].x - p[0].x) / r.h, (p[2].y - p[0].y) / r.h, 0, 0};
    m.tx = p[0].x - r.x * m.a - r.y * m.c;
    m.ty = p[0].y - r.x * m.b - r.y * m.d;
    return a.put_new(2, std::make_shared<MatrixObject>(m));
}

// GDI+ keeps single precision.
Transform rounded(const Transform& m) { return {float(m.a), float(m.b), float(m.c), float(m.d), float(m.tx), float(m.ty)}; }

bool invertible(const Transform& m) { return std::abs(determinant(m)) >= 1e-9; }

Va test_control(Args& a) {
    enum { ForceBilinear, NoICM, GetBuildNumber };
    if (a.i32(0) == GetBuildNumber) return a.put<Word>(1, 19045); // that of the system
    return a.i32(0) == ForceBilinear || a.i32(0) == NoICM ? NotImplemented : InvalidParameter;
}

constexpr Entry matrices[]{
    {"GdipTestControl", test_control},
    {"GdiplusStartup", startup},
    {"GdiplusShutdown", [](Args& a) -> Va { a.e.tokens.erase(a.at(0)); return 0; }},
    {"GdiplusNotificationHook", [](Args& a) -> Va { return a.put<Va>(0, 0x6764697400ull); }},
    {"GdiplusNotificationUnhook", [](Args&) -> Va { return 0; }},
    {"GdipAlloc", [](Args& a) -> Va { return a.e.vm.allocate(a.at(0)); }},
    {"GdipFree", [](Args& a) -> Va { if (a.at(0)) a.e.vm.release(a.at(0)); return 0; }},
    {"GdipCreateMatrix", [](Args& a) -> Va { return a.put_new(0, std::make_shared<MatrixObject>()); }},
    {"GdipCreateMatrix2", [](Args& a) -> Va {
        return a.put_new(6, std::make_shared<MatrixObject>(Transform{a.real(0), a.real(1), a.real(2), a.real(3), a.real(4), a.real(5)}));
    }},
    {"GdipCreateMatrix3", matrix_from_rect<false>},
    {"GdipCreateMatrix3I", matrix_from_rect<true>},
    {"GdipCloneMatrix", [](Args& a) -> Va { return a.put_new(1, std::make_shared<MatrixObject>(a.object<MatrixObject>(0)->m)); }},
    {"GdipDeleteMatrix", [](Args& a) -> Va { a.object<MatrixObject>(0); a.e.objects.erase(a.at(0)); return Ok; }},
    {"GdipSetMatrixElements", [](Args& a) -> Va {
        a.object<MatrixObject>(0)->m = {a.real(1), a.real(2), a.real(3), a.real(4), a.real(5), a.real(6)};
        return Ok;
    }},
    {"GdipGetMatrixElements", [](Args& a) -> Va {
        const auto m = a.object<MatrixObject>(0)->m;
        return a.put(1, std::array<float, 6>{float(m.a), float(m.b), float(m.c), float(m.d), float(m.tx), float(m.ty)});
    }},
    {"GdipMultiplyMatrix", [](Args& a) -> Va {
        const auto by = a.object<MatrixObject>(1);
        auto& m = a.object<MatrixObject>(0)->m;
        multiply(m, by->m, a.word(2));
        m = rounded(m);
        return Ok;
    }},
    {"GdipTranslateMatrix", [](Args& a) -> Va {
        auto& m = a.object<MatrixObject>(0)->m;
        multiply(m, CGAffineTransformMakeTranslation(a.real(1), a.real(2)), a.word(3));
        m = rounded(m);
        return Ok;
    }},
    {"GdipScaleMatrix", [](Args& a) -> Va {
        auto& m = a.object<MatrixObject>(0)->m;
        multiply(m, CGAffineTransformMakeScale(a.real(1), a.real(2)), a.word(3));
        m = rounded(m);
        return Ok;
    }},
    {"GdipRotateMatrix", [](Args& a) -> Va {
        auto& m = a.object<MatrixObject>(0)->m;
        multiply(m, rotation(a.real(1)), a.word(2));
        m = rounded(m);
        return Ok;
    }},
    {"GdipShearMatrix", [](Args& a) -> Va {
        auto& m = a.object<MatrixObject>(0)->m;
        multiply(m, Transform{1, a.real(2), a.real(1), 1, 0, 0}, a.word(3));
        m = rounded(m);
        return Ok;
    }},
    {"GdipInvertMatrix", [](Args& a) -> Va {
        auto& m = a.object<MatrixObject>(0)->m;
        require(invertible(m));
        m = CGAffineTransformInvert(m);
        return Ok;
    }},
    {"GdipTransformMatrixPoints", transform_points<false, false>},
    {"GdipTransformMatrixPointsI", transform_points<true, false>},
    {"GdipVectorTransformMatrixPoints", transform_points<false, true>},
    {"GdipVectorTransformMatrixPointsI", transform_points<true, true>},
    {"GdipIsMatrixInvertible", [](Args& a) -> Va { return a.put_flag(1, invertible(a.object<MatrixObject>(0)->m)); }},
    {"GdipIsMatrixIdentity", [](Args& a) -> Va { return a.put_flag(1, CGAffineTransformIsIdentity(a.object<MatrixObject>(0)->m)); }},
    {"GdipIsMatrixEqual", [](Args& a) -> Va {
        a.need({2});
        return a.put_flag(2, CGAffineTransformEqualToTransform(a.object<MatrixObject>(0)->m, a.object<MatrixObject>(1)->m));
    }},
};

// The part of the documented API without an implementation. A call reports
// that, and programs that resolve every name at startup can still run.
constexpr std::string_view absent[]{
    "GdipComment", "GdipConvertToEmfPlus", "GdipConvertToEmfPlusToFile", "GdipConvertToEmfPlusToStream",
    "GdipCreateBitmapFromDirectDrawSurface", "GdipCreateMetafileFromEmf", "GdipCreateMetafileFromFile",
    "GdipCreateMetafileFromStream", "GdipCreateMetafileFromWmf", "GdipCreateMetafileFromWmfFile",
    "GdipCreateStreamOnFile", "GdipEmfToWmfBits",
    "GdipEnumerateMetafileDestPoint", "GdipEnumerateMetafileDestPointI", "GdipEnumerateMetafileDestPoints",
    "GdipEnumerateMetafileDestPointsI", "GdipEnumerateMetafileDestRect", "GdipEnumerateMetafileDestRectI",
    "GdipEnumerateMetafileSrcRectDestPoint", "GdipEnumerateMetafileSrcRectDestPointI",
    "GdipEnumerateMetafileSrcRectDestPoints", "GdipEnumerateMetafileSrcRectDestPointsI",
    "GdipEnumerateMetafileSrcRectDestRect", "GdipEnumerateMetafileSrcRectDestRectI",
    "GdipGetHemfFromMetafile", "GdipGetMetafileDownLevelRasterizationLimit", "GdipGetMetafileHeaderFromEmf",
    "GdipGetMetafileHeaderFromFile", "GdipGetMetafileHeaderFromMetafile", "GdipGetMetafileHeaderFromStream",
    "GdipGetMetafileHeaderFromWmf", "GdipPlayMetafileRecord", "GdipRecordMetafile", "GdipRecordMetafileFileName",
    "GdipRecordMetafileFileNameI", "GdipRecordMetafileI", "GdipRecordMetafileStream", "GdipRecordMetafileStreamI",
    "GdipSetMetafileDownLevelRasterizationLimit", "GdipSetImageAttributesICMMode",
    "GdipSetImageAttributesOutputChannelColorProfile",
};

const std::unordered_map<std::string_view, Handler>& calls() {
    static const auto map = [] {
        std::unordered_map<std::string_view, Handler> all;
        for (const auto topic : {matrix_calls(), graphics_calls(), path_calls(), region_calls(), brush_calls(), pen_calls(), image_calls(),
                                 attribute_calls(), text_calls()})
            for (const auto& entry : topic) all.emplace(entry.name, entry.run);
        for (const auto name : absent) all.emplace(name, [](Args&) -> Va { return NotImplemented; });
        return all;
    }();
    return map;
}

} // namespace

std::span<const Entry> matrix_calls() { return matrices; }

} // namespace gdip

struct GdiPlus::Impl : gdip::Engine { using Engine::Engine; };

GdiPlus::GdiPlus(Memory& memory, VirtualMemory& vm, Gui& gui, Files& files)
    : memory_(memory), vm_(vm), gui_(gui), files_(files) {}
GdiPlus::~GdiPlus() = default;

GdiPlus::Impl& GdiPlus::ensure_impl() {
    if (auto* p = impl_ptr_.load(std::memory_order_acquire)) return *p;
    std::lock_guard lock(init_mutex_);
    if (!impl_) {
        auto made = std::make_unique<Impl>(memory_, vm_, gui_, files_);
        made->service = service_;
        impl_ptr_.store(made.get(), std::memory_order_release);
        impl_ = std::move(made);
    }
    return *impl_;
}

void GdiPlus::bind(RegisterService service) {
    std::lock_guard lock(init_mutex_);
    service_ = std::move(service);
    if (impl_) {
        gdip::Engine::Guard guard(impl_->lock);
        impl_->service = service_;
    }
}
bool GdiPlus::supports(std::string_view name) {
    // Import classification also asks about names from unrelated DLLs.
    return name.starts_with("Gdip") && gdip::calls().contains(name);
}

Va GdiPlus::live_objects() const {
    auto* p = impl_ptr_.load(std::memory_order_acquire);
    if (!p) return 0;
    gdip::Engine::Guard guard(p->lock);
    return p->objects.size();
}

std::optional<Va> GdiPlus::dispatch(std::string_view name, Call& c) {
    if (!name.starts_with("Gdip")) return std::nullopt;
    const auto it = gdip::calls().find(name);
    if (it == gdip::calls().end()) return std::nullopt;
    auto& impl = ensure_impl();
    gdip::Engine::Guard guard(impl.lock);
    gdip::Args args(impl, c);
    // Startup, shutdown and the allocator are all that work on their own.
    if (impl.tokens.empty() && !name.starts_with("Gdiplus") && name != "GdipAlloc" && name != "GdipFree") return gdip::GdiplusNotInitialized;
    try {
        return it->second(args);
    } catch (const gdip::Failure& f) {
        return f.status;
    } catch (const MemoryFault&) {
        return gdip::InvalidParameter;
    } catch (const std::bad_alloc&) {
        return gdip::OutOfMemory;
    }
}

} // namespace transmute::win64
