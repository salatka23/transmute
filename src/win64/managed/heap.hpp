#pragma once

#include "win64/managed/metadata.hpp"

#include <array>
#include <bit>
#include <memory>
#include <unordered_map>

namespace transmute::win64::managed::detail {

// CIL stack values are explicitly tagged. Object references index the
// invocation's managed heap. No CIL integer can become a native pointer.
enum class Kind { Int, Long, Native, Float, Ref, Handle, Function, Record, Argument, Local, Element, Field, Static, Box };
struct Value {
    Va bits{};
    Kind kind{};
    Word shape{};
    bool operator==(const Value&) const = default;
    static Value i4(Word value) { return {value,Kind::Int}; }
    static Value ref(Va id = 0) { return {id,Kind::Ref}; }
    static Value address(Kind kind, Va owner, Word slot) { return {(owner << 32) | slot,kind}; }
    bool address() const { return kind >= Kind::Argument; }
    static Value fp(double n) { return {std::bit_cast<Va>(n),Kind::Float}; }
    double real() const { return std::bit_cast<double>(bits); }
    std::int64_t integer() const {
        if (kind != Kind::Int && kind != Kind::Long && kind != Kind::Native) fail("expected integer value");
        if (kind == Kind::Int) return std::bit_cast<std::int32_t>(static_cast<Word>(bits));
        return std::bit_cast<std::int64_t>(bits);
    }
    Value resized(Va result) const {
        if (kind == Kind::Int) return i4(static_cast<Word>(result));
        if (kind == Kind::Native || kind == Kind::Long) return {result,kind};
        fail("expected numeric value");
    }
};

struct Context {
    std::vector<Type> method, owner;
    auto operator<=>(const Context&) const = default;
    Type bind(Type t) const {
        const auto var = t.element ? t.element : t.kind;
        if (var != MethodVar && var != Var) return t;
        const auto& arguments = var == MethodVar ? method : owner;
        if (t.token >= arguments.size()) fail("unbound generic parameter");
        const auto bound = arguments[t.token];
        return t.element ? Type{t.kind,bound.kind,bound.token,bound.image} : bound;
    }
};

struct Function {
    const Method* method;
    Context context;
    Value receiver;
    bool operator==(const Function&) const = default;
};

// Only indices and scalar configuration live outside normal traced slots.
// A key or value is always rooted by the owning Item's elements vector.
struct DictionaryData {
    Type value;
    bool folded{};
    std::unordered_multimap<std::size_t,Word> buckets;
    std::vector<Word> free;
};

enum class Codec : Byte { Utf8, Utf16LE, Utf16BE, Utf32LE, Utf32BE, Ascii };
struct EncodingInfo {
    Codec codec{Codec::Utf8};
    bool preamble{}, strict{};
};

struct StreamState {
    Word origin{}, length{}, capacity{}, position{};
    bool open{true}, readable{true}, writable{true}, exposed{}, expandable{}, leave_open{};
    bool file_backed{};
    Va append_floor{};
    FileCursor file;
};

struct TextStreamState {
    Word buffer{}, position{}, pending{};
    std::array<Byte,4> carry{};
    bool open{true}, initial{true}, detect{}, leave_open{}, auto_flush{}, short_read{};
};

struct CursorState {
    Word index{}, version{};
    bool done{}, tail{}, active{};
};

struct TracePoint {
    const Method* method;
    Word id, offset;
};
struct ExceptionData {
    std::string base; // first framework base for user-defined exceptions
    std::vector<TracePoint> trace;
};

struct Item {
    enum Tag { Text, Sequence, Instance, Box, Exception, Delegate, MethodHandle, Weak, List, Builder, Dictionary,
               StringComparer, Encoding, Stream, BinaryReader, BinaryWriter, Query, Cursor,
               StreamReader, StreamWriter, StringReader, StringWriter,
               RuntimeType, AssemblyInfo, ReflectedMethod, ReflectedField, Task, CompletionSource,
               TaskGroup, ErrorList } tag;
    EncodingInfo encoding;
    std::unique_ptr<ExceptionData> exception;
    std::unique_ptr<Function> function;
    std::unique_ptr<DictionaryData> dictionary;
    std::unique_ptr<StreamState> stream;
    std::unique_ptr<TextStreamState> io;
    std::unique_ptr<CursorState> cursor;
    Value weak = Value::ref();
    Value inner = Value::ref();
    Token type{};
    Word version{}, capacity{};
    Type content{}; // actual element or boxed type, including type arguments
    std::u16string text;
    // Byte[] contains no object handles. Its storage is charged and reclaimed
    // with the array, and never scanned as tagged GC roots. An interior
    // managed address still identifies this owner and an element index.
    std::unique_ptr<std::vector<Byte>> packed;
    std::vector<Value> elements;
    std::size_t length() const { return packed ? packed->size() : elements.size(); }
    Value get(std::size_t index) const {
        return packed ? Value::i4(packed->at(index)) : elements.at(index);
    }
    std::map<Token,Value> fields;
};

// Single-threaded, nonmoving managed heap. Object IDs are monotonic: a
// stale managed reference cannot acquire the identity of a later object.
// Roots are scoped to active CLI frames and native-to-managed transitions.
class Heap {
public:
    static constexpr Va limit = 64u << 20;
    explicit Heap(Result& stats) : stats_(stats) {}

    class Roots {
        friend class Heap;
        Heap& heap_;
        Roots* previous_;
        std::function<void()> trace_;
    public:
        template<class F>
        Roots(Heap& heap, F trace) : heap_(heap), previous_(heap.roots_), trace_(std::move(trace)) {
            heap_.roots_ = this;
        }
        Roots(const Roots&) = delete;
        Roots& operator=(const Roots&) = delete;
        ~Roots() { heap_.roots_ = previous_; }
    };

    Value allocate(Item::Tag tag, Token type = 0);
    Value pointer(const Method& method, const Context& context, Value receiver);
    const Function& function(Value address) const;
    Item& at(Value ref);
    void grow(Value owner, Va bytes);
    void keep(Va bytes);
    bool due(Va additional = 0) const {
        return stats_.live_bytes >= next_sweep_ || additional > limit-kept_-stats_.live_bytes;
    }
    void trace(Value value);
    void collect();

private:
    struct Entry {
        Item object;
        Va bytes{};
        bool marked{};
    };
    Result& stats_;
    Roots* roots_{};
    std::unordered_map<Word,Entry> entries_;
    std::vector<Word> pending_;
    Word next_id_{};
    Va kept_{}, next_sweep_{1u << 20};

    Entry& get(Va id);
    void account(Entry& entry, Va bytes);
};

} // namespace transmute::win64::managed::detail
