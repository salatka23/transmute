#pragma once

#include "win64/gui/gdiplus.hpp"
#include "win64/gui/gdiplus_core.hpp"

#include "win64/abi/call.hpp"
#include "win64/gui/gui.hpp"
#include "win64/runtime/vm.hpp"

#include <atomic>
#include <initializer_list>
#include <map>
#include <set>
#include <string_view>
#include <thread>
#include <unordered_map>

// The flat API over the objects of gdiplus_core.hpp. Each topic has a table
// of functions; a function gets its arguments by position and returns a
// status, or throws one.
namespace transmute::win64::gdip {

struct LogFont {
    int height, width, escapement, orientation, weight;
    Byte italic, underline, strike, charset, out, clip, quality, pitch;
};
static_assert(sizeof(LogFont) == 28);

struct DibHeader {
    Word size; int width, height; Short planes, depth; Word compression, length; int xres, yres; Word used, important;
};
static_assert(sizeof(DibHeader) == 40);

class Args;

// Shared by all threads of a program behind one lock, which is released
// while guest code runs.
struct Engine {
    Memory& memory;
    VirtualMemory& vm;
    Gui& gui;
    Files& files;
    GdiPlus::RegisterService service;

    struct Lock final : Callout {
        std::mutex mutex;
        std::atomic<std::thread::id> owner{};
        unsigned depth{};
        unsigned leave() override {
            const auto token = std::exchange(depth, 0);
            owner.store({}, std::memory_order_relaxed);
            mutex.unlock();
            return token;
        }
        void enter(unsigned token) override {
            mutex.lock();
            owner.store(std::this_thread::get_id(), std::memory_order_relaxed);
            depth = token;
        }
    } lock;
    struct Guard {
        Lock& lock;
        Callout* previous{};
        bool outer{};
        explicit Guard(Lock& l) : lock(l) {
            if (lock.owner.load(std::memory_order_relaxed) == std::this_thread::get_id()) { ++lock.depth; return; }
            lock.enter(1);
            outer = true;
            previous = std::exchange(active_callout, &lock);
        }
        ~Guard() {
            if (!outer) { --lock.depth; return; }
            active_callout = previous;
            lock.leave();
        }
        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;
    };

    std::unordered_map<Va, std::shared_ptr<Object>> objects;
    Va last{0x6764690000};
    // A family has one address, however often a program asks for it.
    struct Named { Va handle; unsigned uses; };
    std::map<const Object*, Named> families;
    Va generic_default{}, generic_typographic{}, installed{};
    std::vector<std::shared_ptr<Collection>> collections;
    Va hook{}, unhook{};
    std::set<Va> tokens;             // of the startups that no shutdown has ended
    Va last_token{};
    Word next_state{1};

    Engine(Memory& m, VirtualMemory& v, Gui& g, Files& f) : memory(m), vm(v), gui(g), files(f) {}

    Va add(std::shared_ptr<Object> object) {
        last += 16;
        objects.emplace(last, std::move(object));
        return last;
    }
    Va add_family(std::shared_ptr<Family> family);
    template<class T> std::shared_ptr<T> get(Va handle) const {
        const auto it = objects.find(handle);
        auto object = it == objects.end() ? nullptr : std::dynamic_pointer_cast<T>(it->second);
        require(object != nullptr);
        return object;
    }
    template<class T> std::shared_ptr<T> maybe(Va handle) const { return handle ? get<T>(handle) : nullptr; }

    Va gdi(Call& c, std::string_view name, std::initializer_list<Va> args) {
        Call nested(c, std::span<const Va>(args.begin(), args.size()));
        return gui.dispatch(name, nested).value_or(0);
    }
    std::vector<Byte> read_stream(Call& c, Va stream);
    void write_stream(Call& c, Va stream, std::span<const Byte> data);
    std::vector<Byte> read_file(Call& c, Va name);
    void write_file(Call& c, std::u16string_view name, std::span<const Byte> data);
    // Pixels of a GDI bitmap, top row first, with its depth.
    struct Raster { int width{}, height{}, depth{}; std::vector<Word> pixels; };
    Raster read_hbitmap(Call& c, Va bitmap);
};

// Guest memory for the length of a call.
struct Scratch {
    VirtualMemory& vm;
    Va at;
    Scratch(VirtualMemory& v, std::size_t n) : vm(v), at(v.allocate(std::max<std::size_t>(n, 16))) { require(at != 0, OutOfMemory); }
    ~Scratch() { vm.release(at); }
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
};

class Args {
public:
    Engine& e;
    Call& c;
    Memory& m;
    Args(Engine& engine, Call& call) : e(engine), c(call), m(engine.memory) {}

    Va at(unsigned i) const { return c.arg(i); }
    int i32(unsigned i) const { return int(Word(c.arg(i))); }
    Word word(unsigned i) const { return Word(c.arg(i)); }
    bool flag(unsigned i) const { return word(i) != 0; }
    float real(unsigned i) const { return c.fp<float>(i); }
    float number(unsigned i, bool whole) const { return whole ? float(i32(i)) : real(i); }
    PointF point(unsigned i, bool whole) const { return {number(i, whole), number(i + 1, whole)}; }
    RectF rect(unsigned i, bool whole) const { return {number(i, whole), number(i + 1, whole), number(i + 2, whole), number(i + 3, whole)}; }

    template<class T> std::shared_ptr<T> object(unsigned i) const { return e.get<T>(at(i)); }
    template<class T> std::shared_ptr<T> maybe(unsigned i) const { return e.maybe<T>(at(i)); }

    // Every pointer named must be there.
    void need(std::initializer_list<unsigned> list) const { for (const auto i : list) require(at(i) != 0); }
    template<class T> Va put(unsigned i, const T& value) const {
        require(at(i) != 0);
        m.write(at(i), value);
        return Ok;
    }
    Va put_real(unsigned i, double value) const { return put<float>(i, float(value)); }
    Va put_flag(unsigned i, bool value) const { return put<Word>(i, value); }
    template<class T> Va put_new(unsigned i, std::shared_ptr<T> object) const {
        require(at(i) != 0);
        m.write<Va>(at(i), e.add(std::move(object)));
        return Ok;
    }
    Va put_rect(unsigned i, RectF r, bool whole) const {
        if (!whole) return put(i, r);
        const auto n = [](float v) { return int(std::lround(v)); };
        return put(i, RectI{n(r.x), n(r.y), n(r.w), n(r.h)});
    }

    template<class T> std::vector<T> list(Va from, std::size_t count) const {
        require(from != 0 && count <= (std::size_t(1) << 24));
        std::vector<T> out(count);
        if (count) m.read(from, out.data(), count * sizeof(T));
        return out;
    }
    template<class T> void put_list(Va to, std::span<const T> list) const {
        require(to != 0);
        if (!list.empty()) m.write(to, list.data(), list.size_bytes());
    }
    std::vector<PointF> points(unsigned at_, int count, bool whole) const;
    std::vector<RectF> rects(unsigned at_, int count, bool whole) const;
    RectF rect_at(unsigned i, bool whole) const;
    void put_points(Va to, std::span<const PointF> list, bool whole) const;
};

using Handler = Va (*)(Args&);
struct Entry { std::string_view name; Handler run; };
std::span<const Entry> matrix_calls();
std::span<const Entry> graphics_calls();
std::span<const Entry> path_calls();
std::span<const Entry> region_calls();
std::span<const Entry> brush_calls();
std::span<const Entry> pen_calls();
std::span<const Entry> image_calls();
std::span<const Entry> attribute_calls();
std::span<const Entry> text_calls();

// An effect of GDI+ 1.1, by its place in effect_kinds.
struct Effect final : Object {
    std::size_t kind{};
    std::vector<Byte> parameters;
};
// Fails for the effects that are not implemented.
void apply(const Effect& effect, Image& image, RectI area);

// MatrixOrderPrepend 0 or MatrixOrderAppend 1.
inline void multiply(Transform& m, const Transform& by, Word order) {
    require(order <= 1);
    m = order ? CGAffineTransformConcat(m, by) : CGAffineTransformConcat(by, m);
}
inline Transform rotation(float degrees) { return CGAffineTransformMakeRotation(degrees * 3.14159265358979323846 / 180); }
inline Transform or_identity(const std::shared_ptr<MatrixObject>& m) { return m ? m->m : CGAffineTransformIdentity; }

} // namespace transmute::win64::gdip
