#pragma once

// The object model shared by the DirectWrite modules. Every COM object is a
// small block of guest heap holding one table pointer per interface chain;
// its state lives here, keyed by address. Interfaces a guest passes in are
// called back through their own tables.
//
// The DirectWrite lock is released around every guest callback, so a method
// must hold a Ptr (or a Pin) on whatever it uses afterwards. Guest
// references are never dropped from a destructor directly: they queue and
// are released when the service returns.

#include "win64/abi/call.hpp"
#include "win64/runtime/vm.hpp"

#include <array>
#include <cmath>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace transmute::win64::dwrite {

using Byte = std::uint8_t;
using Word = std::uint32_t;
using Short = std::uint16_t;
using Name = std::string_view;

constexpr Word ok = 0, invalid = 0x80070057u, bad_pointer = 0x80004003u, no_interface = 0x80004002u,
               unsupported = 0x80004001u, no_memory = 0x8007000eu, insufficient = 0x8007007au,
               failure = 0x80004005u;
constexpr Word bad_format = 0x88985000u, unexpected = 0x88985001u, no_font = 0x88985002u,
               file_missing = 0x88985003u, file_denied = 0x88985004u, already_registered = 0x88985006u,
               no_color = 0x8898500cu;

struct Failure { Word code; };
inline void check(Va hr) { if (Word(hr) & 0x80000000u) throw Failure{Word(hr)}; }

struct Guid {
    Word first{};
    Short second{}, third{};
    std::array<Byte, 8> tail{};
    bool operator==(const Guid&) const = default;
};
static_assert(sizeof(Guid) == 16);
constexpr Guid unknown_id{0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};

// One object: `refs` belong to the guest and to objects that visibly share
// it, `pins` only keep it alive here.
class Host;
struct Interface { Guid id; unsigned facet; };
struct Facet { Name name; unsigned slots; };
struct Class {
    std::span<const Facet> facets;
    std::span<const Interface> ids;
};

class Object {
public:
    Host& host;
    const Class& type;
    Va address{};
    Word refs{1}, pins{};

    Object(Host& h, const Class& t) : host(h), type(t) {}
    virtual ~Object();
    Object(const Object&) = delete;
    Object& operator=(const Object&) = delete;
    virtual Va method(Call& c, unsigned facet, unsigned slot) = 0;
    // Another object standing behind an interface of this one.
    virtual bool query(Call&, const Guid&, unsigned /*out*/) { return false; }
    // Called when the first visible reference appears or the last goes.
    virtual void shown(bool) {}
    Word ref() {
        if (!refs++) shown(true);
        return refs;
    }
    void unref();
    void unpin();
};

// A visible reference.
template<class T> class Ptr {
    T* object_{};
public:
    Ptr() = default;
    Ptr(std::nullptr_t) {}
    explicit Ptr(T* o) : object_(o) { if (o) o->ref(); }
    static Ptr adopt(T* o) { Ptr p; p.object_ = o; return p; }
    Ptr(const Ptr& o) : Ptr(o.object_) {}
    Ptr(Ptr&& o) noexcept : object_(std::exchange(o.object_, nullptr)) {}
    template<class U> Ptr(const Ptr<U>& o) : Ptr(static_cast<T*>(o.get())) {}
    ~Ptr() { if (object_) object_->unref(); }
    Ptr& operator=(Ptr o) noexcept { std::swap(object_, o.object_); return *this; }
    T* get() const { return object_; }
    T* operator->() const { return object_; }
    T& operator*() const { return *object_; }
    explicit operator bool() const { return object_ != nullptr; }
    T* release() { return std::exchange(object_, nullptr); }
};

// A reference the guest does not see in the count.
template<class T> class Pin {
    T* object_{};
public:
    Pin() = default;
    explicit Pin(T* o) : object_(o) { if (o) ++o->pins; }
    Pin(const Pin& o) : Pin(o.object_) {}
    Pin(Pin&& o) noexcept : object_(std::exchange(o.object_, nullptr)) {}
    ~Pin() { if (object_) object_->unpin(); }
    Pin& operator=(Pin o) noexcept { std::swap(object_, o.object_); return *this; }
    T* get() const { return object_; }
    T* operator->() const { return object_; }
    T& operator*() const { return *object_; }
    explicit operator bool() const { return object_ != nullptr; }
};

struct Store; // font state every factory of the process shares

// Serializes one library's state. The lock is released, together with any
// lock this thread took before it, while guest code runs.
class Hold final : Callout {
    std::mutex& mutex_;
    Callout* previous_;
public:
    explicit Hold(std::mutex& m) : mutex_(m), previous_(active_callout) {
        mutex_.lock();
        active_callout = this;
    }
    ~Hold() {
        active_callout = previous_;
        mutex_.unlock();
    }
    unsigned leave() override {
        mutex_.unlock();
        return previous_ ? previous_->leave() : 0;
    }
    void enter(unsigned token) override {
        if (previous_) previous_->enter(token);
        mutex_.lock();
    }
};

using RegisterService = std::function<Va(std::string_view)>;
using SystemCall = std::function<Va(Call&, std::string_view, std::span<const Va>)>;

class Host {
public:
    struct Entry { Object* object; unsigned facet; };

    Memory& memory;
    VirtualMemory& vm;
    RegisterService service;
    SystemCall services;
    std::unordered_map<Va, Entry> objects;
    std::unordered_map<std::string, Va> tables;
    std::vector<Va> dropped;               // guest references to release
    std::vector<std::pair<Name, Va>> later; // GDI handles to delete
    std::shared_ptr<Store> store;

    Host(Memory& m, VirtualMemory& v) : memory(m), vm(v) {}
    ~Host();
    Host(const Host&) = delete;

    Va allocate(std::size_t bytes) {
        const auto address = vm.allocate(bytes, true);
        if (!address) throw Failure{no_memory};
        return address;
    }
    Entry* find(Va address) {
        auto it = objects.find(address);
        return it == objects.end() ? nullptr : &it->second;
    }
    // One of our own objects of type T behind a guest pointer, or null.
    template<class T> T* as(Va address) {
        auto* entry = find(address);
        return entry ? dynamic_cast<T*>(entry->object) : nullptr;
    }
    template<class T> T& get(Va address) {
        auto* object = as<T>(address);
        if (!object) throw Failure{invalid};
        return *object;
    }
    void publish(Object& object);
    void forget(Object& object);
    template<class T, class... Args> Ptr<T> make(Args&&... args) {
        auto object = Ptr<T>::adopt(new T(*this, std::forward<Args>(args)...));
        publish(*object);
        return object;
    }
    Va table(const Facet& facet);
    // A system service, called as the guest thread itself.
    Va system(Call& c, Name name, std::initializer_list<Va> args) {
        if (!services) throw Failure{unsupported};
        return services(c, name, std::span(args.begin(), args.size()));
    }
    Va dispatch(Name name, Call& c);
    void drain(Call& c);
};

// Temporary guest memory for a call into the guest.
class Block {
    Host& host_;
    Va address_;
public:
    Block(Host& h, std::size_t bytes) : host_(h), address_(h.allocate(std::max<std::size_t>(bytes, 16))) {}
    ~Block() { host_.vm.release(address_); }
    Block(const Block&) = delete;
    Va address() const { return address_; }
    operator Va() const { return address_; }
    template<class T> T read(std::size_t at = 0) const { return host_.memory.read<T>(address_ + at); }
    template<class T> void write(std::size_t at, const T& value) { host_.memory.write(address_ + at, value); }
};

// A counted COM pointer that may be the guest's or one of ours.
class Com {
    Host* host_{};
    Va address_{};
public:
    Com() = default;
    Com(Host& h, Call& c, Va address, bool adopt = false) : host_(&h), address_(address) {
        if (address && !adopt) add(c);
    }
    Com(Com&& o) noexcept : host_(o.host_), address_(std::exchange(o.address_, 0)) {}
    Com& operator=(Com&& o) noexcept { std::swap(host_, o.host_); std::swap(address_, o.address_); return *this; }
    Com(const Com&) = delete;
    ~Com() { reset(); }
    void reset();
    void add(Call& c) const;
    Com copy(Call& c) const { return address_ ? Com(*host_, c, address_) : Com(); }
    Va get() const { return address_; }
    explicit operator bool() const { return address_ != 0; }
    Va release() { return std::exchange(address_, 0); }
    static Va invoke(Call& c, Va object, unsigned slot, std::initializer_list<Va> args);
    static Va invoke_fp(Call& c, Va object, unsigned slot, std::initializer_list<Va> args, unsigned single_mask);
    Va call(Call& c, unsigned slot, std::initializer_list<Va> args = {}) const { return invoke(c, address_, slot, args); }
    // Another interface of the object; empty when it has none.
    Com query(Call& c, const Guid& id) const;
};
Com query(Host& h, Call& c, Va object, const Guid& id);

inline Va bits(float value) {
    Word out;
    std::memcpy(&out, &value, 4);
    return out;
}

// ---------------------------------------------------------------- arguments

template<class T> void put(Call& c, unsigned i, const T& value) {
    if (!c.arg(i)) throw Failure{bad_pointer};
    c.memory.write(c.arg(i), value);
}
template<class T> void put_optional(Call& c, unsigned i, const T& value) {
    if (c.arg(i)) c.memory.write(c.arg(i), value);
}
// Transfer a reference to the guest.
template<class T> Word give(Call& c, unsigned i, Ptr<T> object, unsigned facet = 0) {
    if (!c.arg(i)) throw Failure{bad_pointer};
    c.memory.write(c.arg(i), object ? object->address + 8 * facet : Va{});
    object.release();
    return ok;
}
inline Word give(Call& c, unsigned i, Com object) {
    if (!c.arg(i)) throw Failure{bad_pointer};
    c.memory.write(c.arg(i), object.get());
    object.release();
    return ok;
}
inline Word word(Call& c, unsigned i) { return Word(c.arg(i)); }
inline float real(Call& c, unsigned i) { return c.fp<float>(i); }
template<class T> std::vector<T> array(Call& c, Va address, std::size_t count) {
    if (count > (1u << 24)) throw Failure{invalid};
    std::vector<T> out(count);
    if (count) {
        if (!address) throw Failure{invalid};
        c.memory.read(address, out.data(), count * sizeof(T));
    }
    return out;
}
template<class T> void store(Call& c, Va address, const std::vector<T>& values) {
    if (!values.empty() && address) c.memory.write(address, values.data(), values.size() * sizeof(T));
}
template<class T> Word fill(Call& c, unsigned out, Word capacity, unsigned count, const std::vector<T>& values) {
    put(c, count, Word(values.size()));
    const auto copied = std::min<std::size_t>(capacity, values.size());
    if (copied) {
        if (!c.arg(out)) return bad_pointer;
        c.memory.write(c.arg(out), values.data(), copied * sizeof(T));
    }
    return capacity < values.size() ? insufficient : ok;
}
// A string with its terminator, or nothing but a terminator.
inline Word text_out(Call& c, unsigned i, Word capacity, std::u16string_view text) {
    if (capacity <= text.size()) {
        if (c.arg(i) && capacity) c.memory.write<char16_t>(c.arg(i), 0);
        return insufficient;
    }
    if (!c.arg(i)) return bad_pointer;
    const std::u16string whole(text);
    c.memory.write(c.arg(i), whole.c_str(), (whole.size() + 1) * 2);
    return ok;
}

inline char16_t fold(char16_t ch) { return ch >= u'A' && ch <= u'Z' ? char16_t(ch + 32) : ch; }
inline bool same_name(std::u16string_view a, std::u16string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char16_t x, char16_t y) {
        return fold(x) == fold(y);
    });
}

// ------------------------------------------------------------- wire structs

struct Matrix {
    float xx{1}, xy{}, yx{}, yy{1}, dx{}, dy{};
    bool operator==(const Matrix&) const = default;
    double determinant() const { return double(xx) * yy - double(xy) * yx; }
};
struct Offset { float advance{}, ascender{}; bool operator==(const Offset&) const = default; };
struct Range { Word first, last; };
struct Point { float x{}, y{}; };

struct RunHeader {
    Va face{};
    float em{};
    Word count{};
    Va glyphs{}, advances{}, offsets{};
    Word sideways{}, level{};
};
static_assert(sizeof(RunHeader) == 48);

} // namespace transmute::win64::dwrite
