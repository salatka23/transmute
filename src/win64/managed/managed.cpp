#include "win64/managed/binding.hpp"
#include "win64/managed/heap.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <deque>
#include <cstring>
#include <iomanip>
#include <locale>
#include <sstream>
#include <unordered_map>

namespace transmute::win64::managed {
namespace {

using namespace detail;

// Validation errors and missing framework APIs must never be swallowed by a
// guest catch clause. Only managed throws and specified runtime failures enter
// the two-pass CLI exception search.
struct Signal {
    Value object;
    std::string_view type, message;
    bool preserve{};
};
[[noreturn]] void fault(std::string_view type, std::string_view message) {
    throw Signal{{},type,message};
}

struct Raised {
    Value object;
    Token method;
    Word offset;
    Word target_frame{};
    const Clause* target{};
};

std::string_view exception_base(std::string_view name) {
    if (name == "System.Exception") return "System.Object";
    if (name == "System.Threading.Tasks.TaskCanceledException") return "System.OperationCanceledException";
    if (name == "System.OperationCanceledException") return "System.SystemException";
    if (name == "System.AggregateException") return "System.Exception";
    if (name == "System.SystemException" || name == "System.ApplicationException") return "System.Exception";
    if (name == "System.DivideByZeroException" || name == "System.OverflowException")
        return "System.ArithmeticException";
    if (name == "System.ArgumentNullException" || name == "System.ArgumentOutOfRangeException")
        return "System.ArgumentException";
    if (name == "System.IO.FileNotFoundException" || name == "System.IO.DirectoryNotFoundException" ||
        name == "System.IO.PathTooLongException" || name == "System.IO.EndOfStreamException")
        return "System.IO.IOException";
    if (name == "System.Text.EncoderFallbackException" || name == "System.Text.DecoderFallbackException")
        return "System.ArgumentException";
    if (name == "System.Reflection.TargetException" || name == "System.Reflection.TargetInvocationException" ||
        name == "System.Reflection.TargetParameterCountException") return "System.ApplicationException";
    if (name == "System.MissingMethodException") return "System.MissingMemberException";
    if (name == "System.FieldAccessException" || name == "System.MissingMemberException")
        return "System.MemberAccessException";
    if (name == "System.ObjectDisposedException") return "System.InvalidOperationException";
    constexpr std::string_view system[]{
        "System.InvalidOperationException","System.ArgumentException","System.FormatException",
        "System.ArithmeticException","System.ArrayTypeMismatchException","System.IndexOutOfRangeException",
        "System.NullReferenceException","System.InvalidCastException","System.NotSupportedException",
        "System.NotImplementedException","System.IO.IOException","System.TypeInitializationException",
        "System.Collections.Generic.KeyNotFoundException","System.UnauthorizedAccessException",
        "System.MemberAccessException","System.Reflection.AmbiguousMatchException","System.TypeLoadException"
    };
    return std::ranges::find(system,name) == std::end(system) ? "" : "System.SystemException";
}

Value initial_scalar(Type type) {
    switch (type.kind) {
    case String: case Object: case Class: case Vector: return Value::ref();
    case I8: case U8: return {0,Kind::Long};
    case NativeInt: case NativeUInt: return {0,Kind::Native};
    case R4: case R8: return Value::fp(0);
    default: return {};
    }
}

Value convert(Value value, Byte kind) {
    if (kind == R4 || kind == R8) {
        const double n = value.kind == Kind::Float ? value.real() : static_cast<double>(value.integer());
        return Value::fp(kind == R4 ? static_cast<float>(n) : n);
    }
    const auto bits = static_cast<Va>(value.integer());
    switch (kind) {
    case I1: return Value::i4(static_cast<std::int8_t>(bits));
    case Boolean: case U1: return Value::i4(bits & 255);
    case I2: return Value::i4(static_cast<std::int16_t>(bits));
    case Char: case U2: return Value::i4(bits & 65535);
    case I4: case U4: return Value::i4(bits);
    case I8: return {bits,Kind::Long};
    case U8: return {value.bits,Kind::Long};
    case NativeInt: return {bits,Kind::Native};
    case NativeUInt: return {value.bits,Kind::Native};
    default: fail("unsupported numeric conversion");
    }
}

Value arithmetic(unsigned op, Value a, Value b) {
    if (a.kind == Kind::Float && b.kind == Kind::Float) {
        switch (op) {
        case 0x58: return Value::fp(a.real() + b.real());
        case 0x59: return Value::fp(a.real() - b.real());
        case 0x5a: return Value::fp(a.real() * b.real());
        case 0x5b: return Value::fp(a.real() / b.real());
        case 0x5d: return Value::fp(std::fmod(a.real(),b.real()));
        default: fail("invalid floating arithmetic");
        }
    }
    const auto x = a.integer(), y = b.integer();
    const auto count = b.bits & (a.kind == Kind::Int ? 31 : 63);
    if (op < 0x62 && a.kind != b.kind) {
        if (a.kind == Kind::Native && b.kind == Kind::Int) b = convert(b,NativeInt);
        else if (a.kind == Kind::Int && b.kind == Kind::Native) a = convert(a,NativeInt);
        else fail("incompatible numeric operands");
    }
    if (op >= 0x5b && op <= 0x5e && !y) fault("System.DivideByZeroException","integer divide by zero");
    switch (op) {
    case 0x58: return a.resized(a.bits + b.bits);
    case 0x59: return a.resized(a.bits - b.bits);
    case 0x5a: return a.resized(a.bits * b.bits);
    case 0x5b: case 0x5d:
        if (y == -1 && x == (a.kind == Kind::Int ? INT32_MIN : INT64_MIN)) {
            if (op == 0x5d) return a.resized(0);
            fault("System.OverflowException","integer division overflow");
        }
        return a.resized(op == 0x5b ? x/y : x%y);
    case 0x5c: return a.resized(a.bits / b.bits);
    case 0x5e: return a.resized(a.bits % b.bits);
    case 0x5f: return a.resized(a.bits & b.bits);
    case 0x60: return a.resized(a.bits | b.bits);
    case 0x61: return a.resized(a.bits ^ b.bits);
    case 0x62: return a.resized(a.bits << count);
    case 0x63: return a.resized(x >> count);
    case 0x64: return a.resized(a.bits >> count);
    default: fail("invalid arithmetic");
    }
}

// Short-form branch codes. The .un variants include unordered FP values.
bool compare(unsigned op, Value a, Value b) {
    if (a.address() || b.address()) {
        if (!a.address() || !b.address() || (op != 0x2e && op != 0x33)) fail("bad managed address comparison");
        return (a.kind == b.kind && a.bits == b.bits) == (op == 0x2e);
    }
    if (a.kind == Kind::Float && b.kind == Kind::Float) {
        if (std::isunordered(a.real(),b.real())) return op >= 0x33;
    } else if (a.kind == Kind::Ref || b.kind == Kind::Ref) {
        if (a.kind != b.kind || (op != 0x2e && op != 0x33 && op != 0x35)) fail("bad reference comparison");
        return op == 0x2e ? a.bits == b.bits : a.bits != b.bits;
    }
    const auto order = [&](auto x, auto y) {
        switch (op) {
        case 0x2e: return x == y;
        case 0x2f: case 0x34: return x >= y;
        case 0x30: case 0x35: return x > y;
        case 0x31: case 0x36: return x <= y;
        case 0x32: case 0x37: return x < y;
        case 0x33: return x != y;
        default: fail("invalid comparison");
        }
    };
    if (a.kind == Kind::Float && b.kind == Kind::Float) return order(a.real(),b.real());
    if (op >= 0x33) return order(a.bits,b.bits);
    return order(a.integer(),b.integer());
}

#include "codecs.inc"

// Keep original IL byte offsets throughout dispatch, exception search,
// stack traces and branch validation. A zero next offset marks an operand,
// never a valid instruction (ECMA-335 III.1.7.5).
struct Instruction {
    Word op{}, next{};
    Va operand{};
};

Instruction decode(Bytes code, std::size_t offset) {
    Reader in{code,offset};
    Word op = in.byte();
    unsigned width = 0;
    if (op == 0xfe) {
        const auto ext = in.byte();
        op = 0xfe00 | ext;
        if (ext >= 9 && ext <= 14) width = 2;
        if (ext == 0x12 || ext == 0x19) width = 1;
        if (ext == 6 || ext == 7 || ext == 0x15 || ext == 0x16 || ext == 0x1c) width = 4;
    } else if ((op >= 0x0e && op <= 0x13) || op == 0x1f ||
               (op >= 0x2b && op <= 0x37) || op == 0xde) width = 1;
    else if (op == 0x21 || op == 0x23) width = 8;
    else if (op == 0x45) {
        const auto count = in.number(4);
        in.pos += Va{count} * 4;
        if (in.pos > code.size()) fail("truncated CIL operand");
        return {op,static_cast<Word>(in.pos),count};
    } else if (op == 0x20 || op == 0x22 || (op >= 0x27 && op <= 0x29) ||
               (op >= 0x38 && op <= 0x44) || (op >= 0x6f && op <= 0x75) ||
               op == 0x79 || (op >= 0x7b && op <= 0x81) || op == 0x8c || op == 0x8d || op == 0x8f ||
               (op >= 0xa3 && op <= 0xa5) || op == 0xc2 || op == 0xc6 || op == 0xd0 || op == 0xdd)
        width = 4;
    if (width > code.size()-in.pos) fail("truncated CIL operand");
    Va operand = in.number(std::min(width,4u));
    if (width == 8) operand |= Va{in.number(4)} << 32;
    return {op,static_cast<Word>(in.pos),operand};
}

struct DecodedBody {
    std::vector<Instruction> instructions;
    std::vector<bool> boundaries;

    DecodedBody(const Method& method, std::size_t& available) {
        const Bytes code = method.code;
        // A legal body may be 16 MiB. Bound host expansion independently
        // of the managed heap and retain just the boundary map on overflow.
        if (code.size() <= available/sizeof(Instruction)) {
            instructions.resize(code.size());
            available -= code.size()*sizeof(Instruction);
        } else boundaries.resize(code.size());
        for (std::size_t at=0; at<code.size();) {
            const auto ins = decode(code,at);
            if (instructions.empty()) boundaries[at] = true;
            else {
                instructions[at] = ins;
                // Switch displacements occupy operand slots. Leave next
                // zero there so no branch can enter the table.
                if (ins.op == 0x45) {
                    Reader table{code,at+5};
                    for (Word i=0; i<ins.operand; ++i)
                        instructions[at+5+4*i].operand = table.number(4);
                }
            }
            at = ins.next;
        }
        auto valid = [&](Word pos) { return pos == code.size() || starts(pos); };
        for (const auto& c : method.clauses) {
            if (!valid(c.start) || !valid(c.end) || !valid(c.handler) || !valid(c.finish) ||
                (c.kind == Clause::Filter && !valid(c.value))) fail("invalid exception range boundary");
        }
    }

    bool starts(std::size_t pos) const {
        return instructions.empty() ? pos<boundaries.size() && boundaries[pos] :
                                      pos<instructions.size() && instructions[pos].next;
    }
    Instruction at(Bytes code, std::size_t pos) const {
        return instructions.empty() ? decode(code,pos) : instructions[pos];
    }
    std::int32_t displacement(Bytes code, std::size_t pos) const {
        const Word bits = instructions.empty() ? Reader{code,pos}.number(4) :
                                                static_cast<Word>(instructions[pos].operand);
        return std::bit_cast<std::int32_t>(bits);
    }
};

class Machine {
    Metadata program_;
    Assemblies assemblies_;
    const Host& host_;
    Va budget_;
    Result result_;
    Heap heap_{result_};
    using LocalToken = std::pair<const Metadata*,Token>;
    std::map<LocalToken,Value> literals_;
    std::map<Type,Value> empty_arrays_;
    std::map<Codec,Value> encodings_;
    std::map<std::pair<Type,Token>,Value> reflection_;
    std::map<Type,const Method*> state_methods_;
    std::deque<Value> ready_;
    Value empty_text_ = Value::ref();
    std::map<LocalToken,Word> field_ids_;
    std::vector<LocalToken> fields_;
    struct ClosedType {
        const Metadata* image;
        Token definition;
        std::vector<Type> arguments;
        std::map<Token,Value> fields;
        bool initialized;
        Value failed = Value::ref();
        Type type() const { return {Class,0,definition,image}; }
    };
    std::deque<ClosedType> classes_;
    std::map<std::pair<Type,std::vector<Type>>,Word> class_ids_;
    std::size_t decode_budget_ = 32u << 20;
    std::map<const Method*,DecodedBody> bodies_;
    // Metadata and closed class IDs are stable for this Machine. Descriptors
    // must never capture a Value, receiver, interior address or frame.
    struct MethodSite {
        const Method* target;
        Context bound;
        Word receiver{};
        const Method* override_method{};
    };
    struct FieldSite {
        const Metadata* image;
        Token token;
        Word owner;
        bool shared;
        Word slot{};
        Type type{};
    };
    struct Descriptors {
        std::unordered_map<Token,MethodSite> methods;
        std::unordered_map<Token,FieldSite> fields;
        std::unordered_map<Token,Type> types;
        // A missing numeric value denotes String.Empty. Recreate the
        // managed value at use time so no descriptor retains a GC root.
        std::unordered_map<Token,std::optional<Word>> constants;
    };
    std::map<std::pair<const Metadata*,Context>,Descriptors> descriptors_;
    Descriptors& descriptors(const Metadata& image, const Context& context) {
        auto [it,inserted] = descriptors_.try_emplace({&image,context});
        if (inserted) heap_.keep(sizeof(Descriptors)+128+
            sizeof(Type)*(context.owner.size()+context.method.size()));
        return it->second;
    }

    MethodSite& resolve_method(Descriptors& sites, const Metadata& image, Token token, const Context& context) {
        if (auto it = sites.methods.find(token); it != sites.methods.end()) return it->second;
        Context bound;
        const auto open = image.method_spec(token,bound.method);
        const auto member = image.member(open,false,bound.owner);
        for (auto& t : bound.method) t = context.bind(t);
        for (auto& t : bound.owner) t = context.bind(t);
        const auto& target = assemblies_.method(image,member);
        if (bound.owner.empty() && target.image->arity(target.owner)) bound.owner = context.owner;
        heap_.keep(sizeof(MethodSite)+64+sizeof(Type)*(bound.owner.size()+bound.method.size()));
        return sites.methods.emplace(token,MethodSite{&target,std::move(bound)}).first->second;
    }

    struct Frame {
        std::vector<Value> args, locals;
        const Method* method{};
        std::size_t ip{};
        std::function<bool(const Clause&,Value)> filter;
    };
    std::map<Word,Frame> frames_;
    Word next_frame_{}, search_floor_{};
    // Filters and class initializers have a bounded first pass. Their
    // callers must not catch the transient exception before the filter
    // rejects it or the initializer wraps it.
    struct SearchScope {
        Machine& machine;
        Word previous;
        explicit SearchScope(Machine& m) : machine(m), previous(m.search_floor_) {
            m.search_floor_ = m.next_frame_;
        }
        ~SearchScope() { machine.search_floor_ = previous; }
    };
    Va frame_slots_{}, query_steps_{};
    static constexpr Va heap_limit = Heap::limit;

    void progress() const { if (host_.progress) host_.progress(result_.instructions); }
    Value allocate(Item::Tag tag, Token type = 0) { return heap_.allocate(tag,type); }
    Value text(std::u16string s) {
        if (s.empty() && empty_text_.bits) return empty_text_;
        const auto ref = allocate(Item::Text);
        if (s.empty()) empty_text_ = ref;
        heap_.grow(ref,s.size()*sizeof(char16_t));
        object(ref).text = std::move(s);
        return ref;
    }
    Value sequence(Va length, Type element) {
        const bool packed = element.kind == U1;
        const auto width = packed ? sizeof(Byte) : sizeof(Value);
        if (length > heap_limit/width) fault("System.OverflowException","invalid array length");
        const auto bytes = length*width + (packed ? sizeof(std::vector<Byte>) : 0);
        if (heap_.due(bytes)) heap_.collect();
        const auto ref = allocate(Item::Sequence);
        heap_.grow(ref,bytes);
        auto& item = object(ref);
        item.content = element;
        if (packed) item.packed = std::make_unique<std::vector<Byte>>(length);
        else item.elements.resize(length,initial(element));
        return ref;
    }
    Item& object(Value ref) {
        if (ref.kind != Kind::Ref) fail("invalid object reference");
        if (!ref.bits) fault("System.NullReferenceException","null or invalid object reference");
        return heap_.at(ref);
    }
    Item& object(Value ref, Item::Tag tag) {
        auto& item = object(ref);
        if (item.tag != tag) fail("object type mismatch");
        return item;
    }
    static std::size_t checked_index(const Item& array, Value index) {
        const auto offset = static_cast<Va>(index.integer());
        if (offset >= array.length()) fault("System.IndexOutOfRangeException","array index out of bounds");
        return offset;
    }
    void array_assign(Item& array, std::size_t index, Value value) {
        if (array.packed) array.packed->at(index) = static_cast<Byte>(value.integer());
        else assign(array.elements.at(index),value);
    }
    // Dereferencing an address can yield a scalar from packed storage.
    // Materialized slots are needed only for records and reference types.
    Value load_ref(Value address) {
        if (address.kind != Kind::Element) return dereference(address);
        const auto& array = object(Value::ref(address.bits>>32),Item::Sequence);
        return array.get(checked_index(array,Value::i4(address.bits)));
    }
    void store_ref(Value address, Value value) {
        if (address.kind != Kind::Element) return assign(dereference(address),value);
        auto& array = object(Value::ref(address.bits>>32),Item::Sequence);
        array_assign(array,checked_index(array,Value::i4(address.bits)),value);
    }
    // Managed references identify a live owner and a slot. Frame IDs never
    // repeat during one execution, so a stale local cannot alias a later call.
    static Value& slot(std::vector<Value>& values, Word index) {
        if (index >= values.size()) fail("invalid local or argument index");
        return values[index];
    }
    Value& dereference(Value address) {
        const auto owner = static_cast<Word>(address.bits >> 32);
        const auto index = static_cast<Word>(address.bits);
        switch (address.kind) {
        case Kind::Argument: case Kind::Local: {
            const auto frame = frames_.find(owner);
            if (frame == frames_.end()) fail("expired managed frame address");
            return slot(address.kind == Kind::Argument ? frame->second.args : frame->second.locals,index);
        }
        case Kind::Element: {
            auto& array = object(Value::ref(owner),Item::Sequence);
            if (array.packed) fail("expected a materialized managed slot");
            return slot(array.elements,index);
        }
        case Kind::Static: return classes_.at(owner-1).fields.at(index);
        case Kind::Field: return object(Value::ref(owner),Item::Instance).fields.at(index);
        case Kind::Box: return object(Value::ref(owner),Item::Box).elements.at(0);
        default: fail("expected managed address");
        }
    }
    // Module namespacing also applies to the low word of an interior
    // managed address. Equal FieldDef tokens in two images are unrelated.
    Word field_id(const Metadata& image, Token token) {
        const LocalToken key{&image,token};
        if (const auto it = field_ids_.find(key); it != field_ids_.end()) return it->second;
        heap_.keep(80);
        fields_.push_back(key);
        return field_ids_.emplace(key,static_cast<Word>(fields_.size())).first->second;
    }
    Word class_id(const Metadata& image, Token definition, std::vector<Type> arguments) {
        for (auto& t : arguments) t = assemblies_.definition(t);
        const auto key = std::pair{Type{Class,0,definition,&image},arguments};
        if (const auto it = class_ids_.find(key); it != class_ids_.end()) return it->second;
        if (arguments.size() != image.arity(definition) &&
            !image.delegate(definition,arguments.size())) fail("generic class arity mismatch");
        heap_.keep(sizeof(ClosedType)+2*arguments.size()*sizeof(Type));
        classes_.push_back({&image,definition,arguments,{},false});
        const auto id = static_cast<Word>(classes_.size());
        class_ids_.emplace(key,id);
        return id;
    }
    // An unboxed record is a value, never a guest object reference. A zero
    // record needs only its closed type. Materialize fields on first use,
    // so even large arrays have the specified all-zero default state.
    Value initial(Type type) {
        if (type.kind != ValueType) return initial_scalar(type);
        type = assemblies_.definition(type);
        if (const auto* info = enumeration(type)) return initial_scalar({info->kind});
        if ((type.token>>24) == 1 && type.image && type.image->type_name(type.token) == "System.RuntimeTypeHandle")
            return {0,Kind::Handle,1};
        if (!type.image || (!type.image->record(type.token) && !iterator_type(*type.image,type.token) &&
                            !pair_type(*type.image,type.token) && !async_type(*type.image,type.token)))
            fail("unsupported managed value type " + (type.image ? type.image->type_name(type.token) : "<unknown>"));
        return {0,Kind::Record,class_id(*type.image,type.token,{})};
    }
    Value storage(Value& record) {
        if (record.kind != Kind::Record || !record.shape || record.shape > classes_.size())
            fail("expected a managed value type");
        if (!record.bits) record.bits = allocate(Item::Instance,record.shape).bits;
        return Value::ref(record.bits);
    }
    Value copy(Value value, unsigned depth = 0) {
        if (value.kind != Kind::Record || !value.bits) return value;
        if (depth >= 64) fail("managed value nesting limit");
        const auto& source = object(Value::ref(value.bits),Item::Instance).fields;
        value.bits = 0;
        auto& target = object(storage(value)).fields;
        heap_.grow(value,64*source.size());
        for (const auto& [id,field] : source) target.emplace(id,copy(field,depth+1));
        return value;
    }
    void assign(Value& slot, Value value, unsigned depth = 0) {
        // Keep the storage identity of already-materialized slots. If a
        // caller holds ref parent.Child.X while overwriting parent.Child,
        // the address must continue to refer to the replacement's X.
        if (slot.kind == Kind::Record && (value.kind != Kind::Record || value.shape != slot.shape))
            fail("incompatible value type store");
        if (slot.kind != Kind::Record || !slot.bits) {
            slot = value;
            return;
        }
        if (value.bits == slot.bits) return;
        if (depth >= 64) fail("managed value nesting limit");
        auto& fields = object(storage(slot)).fields;
        const auto* source = value.bits ? &object(storage(value)).fields : nullptr;
        for (auto& [id,field] : fields) {
            const auto v = source && source->contains(id) ? source->at(id) : Value{0,field.kind,field.shape};
            assign(field,v,depth+1);
        }
        if (source) for (const auto& [id,field] : *source) {
            if (fields.contains(id)) continue;
            heap_.grow(slot,64);
            fields.emplace(id,field);
        }
    }

    // ECMA-335 I.8.9.5 and II.10.5.3. Single-threaded managed execution:
    // recursive access during initialization observes the current fields.
    // Each closed type has its own static data and initialization state.
    void initialize(Word id, bool field, unsigned depth) {
        auto& type = classes_.at(id-1);
        if (type.failed.bits) throw Signal{type.failed,{},{}};
        if (type.initialized) return;
        if (!field && (type.image->cell(2,type.definition & 0xffffff,0) & 0x100000)) return;
        type.initialized = true;
        if (const auto token = type.image->initializer(type.definition)) {
            const auto& init = type.image->method(token);
            if (init.signature.instance || !init.signature.args.empty() || init.signature.result.kind != Void ||
                !init.dll.empty()) fail("invalid type initializer");
            try {
                SearchScope scope(*this);
                call(init,{},depth+1,0,Context{{},type.arguments});
            } catch (const Raised& cause) {
                type.failed = exception("System.TypeInitializationException",type.image->type_name(type.definition));
                object(type.failed).inner = cause.object;
                throw Signal{type.failed,{},{}};
            }
        }
    }
    FieldSite& resolve_field(Descriptors& sites, const Metadata& source, Token reference,
                             bool shared, const Context& context) {
        if (auto it = sites.fields.find(reference); it != sites.fields.end()) {
            if (it->second.shared != shared) fail("invalid field");
            return it->second;
        }
        Context bound;
        const auto local = source.member(reference,true,bound.owner);
        const auto [image,token] = assemblies_.field(source,local);
        for (auto& t : bound.owner) t = context.bind(t);
        if ((token >> 24) != 4 || !!(image->cell(4,token&0xffffff,0)&16) != shared) fail("invalid field");
        const auto owner = image->owner(token);
        if (bound.owner.empty() && image->arity(owner)) bound.owner = context.owner;
        const auto id = class_id(*image,owner,bound.owner);
        heap_.keep(sizeof(FieldSite)+64);
        return sites.fields.emplace(reference,FieldSite{image,token,id,shared}).first->second;
    }
    Value field_address(FieldSite& field, Value ref, unsigned depth) {
        const auto id = field.owner;
        const auto& owner = classes_.at(id-1);
        const auto shared = field.shared;
        if (shared) initialize(id,true,depth);
        else {
            if (ref.address()) {
                auto& slot = dereference(ref);
                ref = slot.kind == Kind::Record ? storage(slot) : slot;
            } else if (ref.kind == Kind::Record) ref = storage(ref);
            const auto actual = object(ref,Item::Instance).type;
            if (actual != id && (!owner.arguments.empty() ||
                !assemblies_.assignable(classes_.at(actual-1).type(),owner.type())))
                fail("invalid field owner");
        }
        auto& fields = shared ? classes_.at(id-1).fields : object(ref).fields;
        if (!field.slot) field.slot = field_id(*field.image,field.token);
        if (!fields.contains(field.slot)) {
            if (!field.type.kind) {
                Reader sig{field.image->blob(field.image->cell(4,field.token&0xffffff,2))};
                if (sig.byte() != 6) fail("invalid field signature");
                field.type = Context{{},owner.arguments}.bind(field.image->type(sig));
            }
            if (shared) heap_.keep(64);
            else heap_.grow(ref,64);
            fields[field.slot] = initial(field.type);
        }
        return Value::address(shared ? Kind::Static : Kind::Field,shared ? id : ref.bits,field.slot);
    }
    Value field_address(const Metadata& source, Token token, bool shared, Value ref,
                        unsigned depth, const Context& context) {
        auto& sites = descriptors(source,context);
        return field_address(resolve_field(sites,source,token,shared,context),ref,depth);
    }
    Type resolve_type(const Metadata& image, Token token, const Context& context) {
        return resolve_type(descriptors(image,context),image,token,context);
    }
    Type resolve_type(Descriptors& sites, const Metadata& image, Token token, const Context& context) {
        if (const auto it = sites.types.find(token); it != sites.types.end()) return it->second;
        const auto type = bind_type(image,token,context);
        heap_.keep(sizeof(Type)+64);
        return sites.types.emplace(token,type).first->second;
    }
    Type bind_type(const Metadata& image, Token token, const Context& context) {
        if ((token >> 24) == 27) return assemblies_.definition(context.bind(image.type_spec(token)));
        auto t = assemblies_.definition({Class,0,token,&image});
        if ((t.token >> 24) != 1) {
            if (t.image->record(t.token) || enumeration(t)) t.kind = ValueType;
            return t;
        }
        const auto kind = primitive(t.image->type_name(t.token));
        return kind == Class ? t : Type{kind};
    }
    static Byte primitive(std::string_view name) {
        constexpr std::string_view names[]{"","", "Boolean","Char","SByte","Byte","Int16","UInt16",
            "Int32","UInt32","Int64","UInt64","Single","Double","String"};
        if (name.starts_with("System.")) {
            for (Byte k = Boolean; k <= String; ++k)
                if (name.substr(7) == names[k]) return k;
            if (name == "System.Object") return Object;
            if (name == "System.IntPtr") return NativeInt;
            if (name == "System.UIntPtr") return NativeUInt;
        }
        return Class;
    }
    static bool reference_type(Type type) {
        return type.kind == Class || type.kind == String || type.kind == Object || type.kind == Vector;
    }
    bool matches(Value ref, Type expected) {
        if (ref.kind != Kind::Ref) return false;
        if (!ref.bits) return reference_type(expected);
        const auto& item = object(ref);
        if (expected.kind == Object) return true;
        if (expected.kind == String) return item.tag == Item::Text;
        if (expected.kind == Vector) {
            if (item.tag != Item::Sequence) return false;
            const Type element{expected.element,0,expected.token,expected.image};
            if (assemblies_.same(item.content,element)) return true;
            if (!reference_type(item.content)) return false;
            if (element.kind == Object) return true;
            return item.content.kind == Class && element.kind == Class &&
                   assemblies_.assignable(item.content,element);
        }
        if (expected.kind == Class) {
            expected = assemblies_.definition(expected);
            if (!expected.image) fail("missing class identity");
            if (item.exception && (expected.token >> 24) == 1) {
                const auto type = expected.image->type_name(expected.token);
                for (std::string_view name = item.exception->base; !name.empty(); name = exception_base(name))
                    if (name == type) return true;
                return false;
            }
            if (item.tag == Item::Sequence) return expected.image->type_name(expected.token) == "System.Array";
            if (item.tag == Item::Box && item.content.kind == ValueType)
                return assemblies_.assignable({Class,0,item.content.token,item.content.image},expected);
            if (item.tag == Item::Task || item.tag == Item::CompletionSource) {
                const auto type = expected.image->type_name(expected.token);
                return item.tag == Item::Task ? (type == task_name || type == result_task) : type == completion_source;
            }
            if (item.tag == Item::RuntimeType || item.tag == Item::AssemblyInfo ||
                item.tag == Item::ReflectedMethod || item.tag == Item::ReflectedField)
                return reflection_receiver(item.tag,expected.image->type_name(expected.token));
            if (item.io) return text_stream_matches(item.tag,expected.image->type_name(expected.token));
            if (item.tag == Item::BinaryReader || item.tag == Item::BinaryWriter) {
                const auto type = expected.image->type_name(expected.token);
                return type == "System.IDisposable" || type == (item.tag == Item::BinaryReader ?
                       "System.IO.BinaryReader" : "System.IO.BinaryWriter");
            }
            if (item.tag == Item::Query || item.tag == Item::Cursor) {
                const auto type = expected.image->type_name(expected.token);
                if (item.tag == Item::Query)
                    return type == enumerable_type || type == "System.Collections.IEnumerable";
                return type == cursor_type || type == "System.Collections.IEnumerator" || type == "System.IDisposable";
            }
            if (item.tag == Item::Stream) {
                const auto type = expected.image->type_name(expected.token);
                return type == "System.IO.Stream" || type == "System.IDisposable" ||
                       type == (item.stream && item.stream->file_backed ? "System.IO.FileStream" : "System.IO.MemoryStream");
            }
            if (item.tag == Item::Encoding)
                return encoding_matches(item.encoding.codec,expected.image->type_name(expected.token));
            if (item.tag == Item::Builder) return expected.image->type_name(expected.token) == "System.Text.StringBuilder";
            if (item.tag == Item::Dictionary) {
                const auto type = expected.image->type_name(expected.token);
                return type == dictionary_name || type == "System.Collections.Generic.IDictionary`2" ||
                       type == "System.Collections.Generic.IEnumerable`1" || type == "System.Collections.IEnumerable";
            }
            if (item.tag == Item::List) {
                const auto type = expected.image->type_name(expected.token);
                if (item.type == array_list_tag)
                    return array_list_type(type) || type == "System.Collections.IEnumerable" || type == "System.ICloneable";
                return type == list_name || type == "System.Collections.Generic.IList`1" ||
                       type == "System.Collections.Generic.IEnumerable`1" ||
                       type == "System.Collections.Generic.ICollection`1" || type == "System.Collections.IEnumerable";
            }
            if (item.tag == Item::Delegate) {
                if (assemblies_.same(classes_.at(item.type-1).type(),expected)) return true;
                const auto type = expected.image->type_name(expected.token);
                return type == "System.Delegate" || type == "System.MulticastDelegate";
            }
            return item.tag == Item::Instance &&
                   assemblies_.assignable(classes_.at(item.type-1).type(),expected);
        }
        return item.tag == Item::Box && assemblies_.same(item.content,expected);
    }
    void store_reference(Value array, Value index, Value ref) {
        auto& target = object(array,Item::Sequence);
        const auto offset = checked_index(target,index);
        if (!reference_type(target.content) || !matches(ref,target.content))
            fault("System.ArrayTypeMismatchException","array type mismatch");
        target.elements[offset] = ref;
    }
    static bool integer_type(Byte kind) {
        return (kind >= I1 && kind <= U8) || kind == NativeInt || kind == NativeUInt;
    }
    static unsigned integer_bits(Byte kind) {
        if (kind == I1 || kind == U1) return 8;
        if (kind == I2 || kind == U2) return 16;
        if (kind == I4 || kind == U4) return 32;
        return 64;
    }
    static bool is_unsigned(Byte kind) {
        return kind == U1 || kind == U2 || kind == U4 || kind == U8 || kind == NativeUInt;
    }

    // ECMA-335 III.3.28Р Р†Р вЂљРІР‚Сљ29. The .un suffix describes how to interpret the
    // input bits, independently of the signedness of the result. Comparing
    // floating inputs against exact powers of two avoids rounding INT64_MAX
    // or UINT64_MAX up to the first unrepresentable result.
    static Value checked_conversion(unsigned op, Value value) {
        constexpr Byte from_unsigned[]{I1,I2,I4,I8,U1,U2,U4,U8,NativeInt,NativeUInt};
        constexpr Byte from_signed[]{I1,U1,I2,U2,I4,U4,I8,U8};
        const bool un = op >= 0x82 && op <= 0x8b;
        const Byte target = un ? from_unsigned[op-0x82] : op <= 0xba ? from_signed[op-0xb3] :
                            op == 0xd4 ? Byte{NativeInt} : Byte{NativeUInt};
        const bool positive = is_unsigned(target);
        const auto magnitude = integer_bits(target) - (positive ? 0 : 1);
        Va bits{};
        if (value.kind == Kind::Float) {
            const auto n = std::trunc(value.real());
            const auto upper = std::ldexp(1.0,static_cast<int>(magnitude));
            if (!(n >= (positive ? 0.0 : -upper) && n < upper))
                fault("System.OverflowException","floating conversion overflow");
            bits = n < 0 ? static_cast<Va>(static_cast<std::int64_t>(n)) : static_cast<Va>(n);
        } else {
            const auto n = value.integer();
            const auto high = UINT64_MAX >> (64-magnitude);
            if (!un && n < 0) {
                bits = static_cast<Va>(n);
                if (positive || bits < ~high) fault("System.OverflowException","negative conversion overflow");
            } else {
                bits = value.bits;
                if (bits > high) fault("System.OverflowException","integer conversion overflow");
            }
        }
        return convert({bits,Kind::Long},target);
    }

    // Checked arithmetic operates at the stack width. Narrowing or relying
    // on signed wraparound before the overflow test loses the exception.
    static Value checked_arithmetic(unsigned op, Value a, Value b) {
        const auto x = a.integer(), y = b.integer();
        if (a.kind != b.kind) {
            if (a.kind == Kind::Native && b.kind == Kind::Int) b = convert(b,NativeInt);
            else if (a.kind == Kind::Int && b.kind == Kind::Native) a = convert(a,NativeInt);
            else fail("incompatible checked operands");
        }
        auto apply = [&](auto lhs, auto rhs) {
            decltype(lhs) result{};
            const bool overflow = op < 0xd8 ? __builtin_add_overflow(lhs,rhs,&result) :
                                  op < 0xda ? __builtin_mul_overflow(lhs,rhs,&result) :
                                              __builtin_sub_overflow(lhs,rhs,&result);
            if (overflow) fault("System.OverflowException","checked arithmetic overflow");
            return a.resized(static_cast<Va>(result));
        };
        if (op & 1) {
            if (a.kind == Kind::Int) return apply(static_cast<Word>(a.bits),static_cast<Word>(b.bits));
            return apply(a.bits,b.bits);
        }
        if (a.kind == Kind::Int) return apply(static_cast<std::int32_t>(x),static_cast<std::int32_t>(y));
        return apply(x,y);
    }

    // NumberStyles.Integer in the guest's invariant culture. Parse the
    // magnitude first to keep the negative endpoint representable.
    std::optional<Value> parse_integer(Byte kind, Value input, bool strict = false) {
        if (input.kind == Kind::Ref && !input.bits) {
            if (strict) fault("System.ArgumentNullException","integer input is null");
            return {};
        }
        const auto bytes = narrow(object(input,Item::Text).text);
        std::string_view s = bytes;
        const auto space = [](char c) { return c == ' ' || (c >= 9 && c <= 13); };
        while (!s.empty() && space(s.front())) s.remove_prefix(1);
        while (!s.empty() && space(s.back())) s.remove_suffix(1);
        const bool negative = !s.empty() && s.front() == '-';
        if (negative || (!s.empty() && s.front() == '+')) s.remove_prefix(1);
        Va magnitude{};
        const auto parsed = std::from_chars(s.data(),s.data()+s.size(),magnitude);
        if (parsed.ec == std::errc::invalid_argument || parsed.ptr != s.data()+s.size()) {
            if (strict) fault("System.FormatException","integer format");
            return {};
        }
        const auto mask = UINT64_MAX >> (64-integer_bits(kind));
        const auto limit = is_unsigned(kind) ? (negative ? 0 : mask) : (mask >> 1) + negative;
        if (parsed.ec == std::errc::result_out_of_range || magnitude > limit) {
            if (strict) fault("System.OverflowException","integer overflow");
            return {};
        }
        return convert({negative ? 0-magnitude : magnitude,Kind::Long},kind);
    }

    std::u16string format(Value value, Byte type = 0, std::u16string_view spec = {}) {
        if (value.kind == Kind::Ref) {
            if (!value.bits) return {};
            auto& item = object(value);
            if (item.tag == Item::Text || item.tag == Item::Builder) return item.text;
            if (item.tag == Item::StringWriter) return object(item.inner,Item::Builder).text;
            if (item.exception) return diagnostic(value);
            if (item.tag == Item::Box) {
                if (const auto* info = enumeration(item.content)) return enum_text(*info,item.elements.at(0),spec);
                return format(item.elements.at(0),item.content.kind,spec);
            }
            fail("unsupported object formatting");
        }
        if (type == Boolean) return value.bits ? u"True" : u"False";
        if (type == Char) return std::u16string(1,static_cast<char16_t>(value.bits));
        const auto code = spec.empty() ? u'G' : spec.front();
        unsigned precision = 0;
        for (std::size_t i = 1; i < spec.size(); ++i) {
            if (spec[i] < '0' || spec[i] > '9') fail("invalid numeric format");
            precision = precision*10 + spec[i]-'0';
            if (precision > 999) fail("numeric precision limit");
        }
        if (value.kind == Kind::Float) {
            std::ostringstream stream;
            stream.imbue(std::locale::classic());
            if (code == 'F' || code == 'f') {
                stream << std::fixed << std::setprecision(spec.size() > 1 ? precision : 2);
            } else if (code == 'g' || code == 'G') {
                stream << std::setprecision(precision ? precision : type == R4 ? 7 : 15);
            } else fail("unsupported floating format");
            stream << value.real();
            return widen(stream.str());
        }
        if (code == 'X' || code == 'x') {
            const auto mask = UINT64_MAX >> (64-integer_bits(type));
            auto result = hex(value.bits & mask,precision);
            if (code == 'X') for (auto& ch : result) if (ch >= 'a' && ch <= 'f') ch -= 'a'-'A';
            return widen(result);
        }
        if (code != 'G' && code != 'g' && code != 'D' && code != 'd') fail("unsupported integer format");
        auto digits = is_unsigned(type) ? std::to_string(value.bits) : std::to_string(value.integer());
        if (code == 'D' || code == 'd') {
            const auto sign = digits.front() == '-' ? 1u : 0u;
            if (digits.size()-sign < precision) digits.insert(sign,precision+sign-digits.size(),'0');
        }
        return widen(digits);
    }

    // The width applies to the formatted field, including a minus sign.
    // Composite format indexes refer only to the argument tail.
    std::u16string composite(std::span<const Value> args) {
        const auto& pattern = object(args.front(),Item::Text).text;
        args = args.subspan(1);
        if (args.size() == 1 && args[0].kind == Kind::Ref && args[0].bits &&
            object(args[0]).tag == Item::Sequence) args = object(args[0]).elements;
        std::u16string out;
        std::size_t i = 0;
        const auto consume = [&](char16_t ch) {
            if (i == pattern.size() || pattern[i] != ch) return false;
            ++i;
            return true;
        };
        const auto number = [&]() {
            const auto start = i;
            unsigned n = 0;
            while (i < pattern.size() && pattern[i] >= '0' && pattern[i] <= '9') {
                n = n*10 + pattern[i++]-'0';
                if (n > 1000000) fail("composite alignment limit");
            }
            if (i == start) fault("System.FormatException","missing composite format number");
            return n;
        };
        while (i < pattern.size()) {
            const auto ch = pattern[i++];
            if ((ch != '{' && ch != '}') || consume(ch)) {
                out += ch;
                continue;
            }
            if (ch == '}') fault("System.FormatException","unmatched composite format brace");
            const auto index = number();
            if (index >= args.size()) fault("System.FormatException","composite format index out of range");
            while (consume(' ')) {}
            bool left = false;
            unsigned width = 0;
            if (consume(',')) {
                while (consume(' ')) {}
                left = consume('-');
                width = number();
                while (consume(' ')) {}
            }
            std::u16string_view spec;
            if (consume(':')) {
                const auto start = i;
                while (i < pattern.size() && pattern[i] != '}') ++i;
                spec = std::u16string_view(pattern).substr(start,i-start);
            }
            if (!consume('}')) fault("System.FormatException","unterminated composite format field");
            const auto part = format(args[index],0,spec);
            const auto padding = width > part.size() ? width-part.size() : 0;
            if (out.size()+part.size()+padding > heap_limit/2) fail("composite string length limit");
            if (!left) out.append(padding,' ');
            out += part;
            if (left) out.append(padding,' ');
        }
        return out;
    }

    void initialize_array(Value array, Value handle) {
        if (handle.kind != Kind::Handle || handle.shape) fail("InitializeArray requires a field handle");
        auto& item = object(array,Item::Sequence);
        // An enum array retains its closed type, but FieldRVA stores
        // raw values at the width of the declared underlying integer.
        const auto kind = storage_kind(item.content);
        const auto size = primitive_size(kind);
        if (!size) fail("unsupported InitializeArray element type");
        if (!handle.bits || handle.bits > fields_.size()) fail("invalid field handle");
        const auto [image,token] = fields_.at(handle.bits-1);
        const auto bytes = image->field_data(token,static_cast<Word>(item.length()*size));
        if (item.packed) {
            std::copy(bytes.begin(),bytes.end(),item.packed->begin());
            return;
        }
        for (std::size_t i = 0; i < item.elements.size(); ++i) {
            Va raw{};
            for (unsigned j = 0; j < size; ++j) raw |= Va{bytes[i*size+j]} << (j*8);
            item.elements[i] = lane_value(raw,kind);
        }
    }

    // ldftn and ldvirtftn produce opaque indices. They cannot be supplied
    // by native integers or converted to a host function address.
    Value pointer(const Method& method, const Context& context, Value receiver) {
        if ((method.flags & 0x400) || method.name == ".ctor" || method.name == ".cctor")
            fail("invalid method pointer target");
        return heap_.pointer(method,context,receiver);
    }
    const Function& function(Value address) const { return heap_.function(address); }
    const Method& virtual_method(const Method& target, Value self, Context& next, MethodSite* site = nullptr) {
        const auto id = object(self,Item::Instance).type;
        const auto& receiver = classes_.at(id-1);
        if (!matches(self,{Class,0,target.owner,target.image}) || target.image != receiver.image ||
            (target.owner == receiver.definition && next.owner != receiver.arguments))
            fail("virtual receiver type mismatch");
        // The site fixes the declared target and closed caller context.
        // Validate every receiver, including hits, before applying its slot.
        const Method* resolved = site && site->receiver == id ? site->override_method : nullptr;
        if (!resolved) {
            resolved = &target.image->method(target.image->virtual_target(target,receiver.definition));
            if (resolved->signature != target.signature) fail("mismatched virtual slot");
            if (site) {
                site->receiver = id;
                site->override_method = resolved;
            }
        }
        if (resolved->owner == receiver.definition) next.owner = receiver.arguments;
        return *resolved;
    }
    static Signature bound_signature(Signature signature, const Context& context) {
        signature.instance = false;
        signature.arity = 0;
        signature.result = context.bind(signature.result);
        for (auto& t : signature.args) t = context.bind(t);
        return signature;
    }
    Value bind_delegate(const Method& ctor, const Signature& invoke, const Context& context,
                        const std::vector<Value>& args) {
        if (ctor.signature != Signature{true,0,{Void},{{Object},{NativeInt}}} ||
            args.size() != 2 || args[0].kind != Kind::Ref) fail("invalid delegate constructor");
        const auto& target = function(args[1]);
        const auto& method = *target.method;
        if (target.receiver.bits && target.receiver != args[0]) fail("mismatched virtual target");
        if (method.signature.instance) {
            if (!args[0].bits) fault("System.ArgumentException","null delegate target");
            if (!matches(args[0],{Class,0,method.owner,method.image})) fail("invalid delegate target");
        } else if (args[0].bits) fail("unsupported closed static delegate");
        if (bound_signature(invoke,context) != bound_signature(method.signature,target.context))
            fail("incompatible delegate signature");
        const auto ref = allocate(Item::Delegate,class_id(*ctor.image,ctor.owner,context.owner));
        heap_.grow(ref,sizeof(Value));
        object(ref).elements.push_back(target.receiver == args[0] ? args[1] :
                                       pointer(method,target.context,args[0]));
        ++result_.methods;
        return ref;
    }
    Value invoke_delegate(const Method& invoke, std::span<const Value> args, const Context& context,
                          unsigned depth) {
        const auto& item = object(args.front(),Item::Delegate);
        const auto& type = classes_.at(item.type-1);
        if (!assemblies_.same(type.type(),{Class,0,invoke.owner,invoke.image}) ||
            type.arguments != context.owner ||
            invoke.image->delegate(invoke.owner,context.owner.size()) != invoke.signature)
            fail("invalid delegate invocation");
        return delegate_targets(item,args.subspan(1),depth);
    }
    Value delegate_targets(const Item& item, std::span<const Value> args, unsigned depth) {
        Value last;
        // Invocation lists never mutate in place. A called method can
        // replace its source delegate, throw, or invoke the list again.
        for (const auto handle : item.elements) {
            const auto& target = function(handle);
            std::vector<Value> actual;
            if (target.method->signature.instance) actual.push_back(target.receiver);
            for (auto v : args) actual.push_back(copy(v));
            last = call(*target.method,std::move(actual),depth+1,0,target.context);
        }
        return last;
    }
    Value delegate_api(const Method& m, std::span<const Value> args) {
        const auto& name = m.name;
        if (name == "GetInvocationList" && m.signature.instance && args.size() == 1) {
            const auto& item = object(args.front(),Item::Delegate);
            const auto refs = sequence(item.elements.size(),{Class,0,m.owner,m.image});
            auto& out = object(refs).elements;
            for (std::size_t i = 0; i < out.size(); ++i) {
                out[i] = allocate(Item::Delegate,item.type);
                heap_.grow(out[i],sizeof(Value));
                object(out[i]).elements.push_back(item.elements[i]);
            }
            return refs;
        }
        const bool compare = name == "op_Equality" || name == "op_Inequality";
        if (m.signature.instance || args.size() != 2 ||
            (!compare && name != "Combine" && name != "Remove"))
            fail("unsupported delegate operation " + name);
        const auto a = args[0], b = args[1];
        if (a.kind != Kind::Ref || b.kind != Kind::Ref) fail("invalid delegate argument");
        if (!a.bits || !b.bits) {
            if (compare) return Value::i4((a == b) == (name == "op_Equality"));
            return a.bits || name == "Remove" ? a : b;
        }
        const auto& left = object(a,Item::Delegate);
        const auto& right = object(b,Item::Delegate);
        const auto& x = left.elements;
        const auto& y = right.elements;
        auto equal = [&](Value p, Value q) { return function(p) == function(q); };
        if (compare) {
            const bool same = left.type == right.type && std::ranges::equal(x,y,equal);
            return Value::i4(same == (name == "op_Equality"));
        }
        if (left.type != right.type) fault("System.ArgumentException","delegate type mismatch");
        std::size_t cut = x.size(), skip{};
        if (name == "Remove") {
            if (y.size() > x.size()) return a;
            // Delete only the last occurrence, including overlapping
            // matches. Prefix lengths bound work even on repeated handlers.
            std::vector<std::size_t> prefix(y.size());
            for (std::size_t i = 1, n = 0; i < y.size(); ++i) {
                while (n && !equal(y[i],y[n])) n = prefix[n-1];
                if (equal(y[i],y[n])) ++n;
                prefix[i] = n;
            }
            for (std::size_t i = 0, n = 0; i < x.size(); ++i) {
                while (n && !equal(x[i],y[n])) n = prefix[n-1];
                if (equal(x[i],y[n])) ++n;
                if (n == y.size()) {
                    cut = i+1-n;
                    skip = n;
                    n = prefix[n-1];
                }
            }
            if (!skip) return a;
            if (skip == x.size()) return Value::ref();
        }
        const auto count = x.size() + (skip ? 0 : y.size()) - skip;
        const auto ref = allocate(Item::Delegate,left.type);
        heap_.grow(ref,count*sizeof(Value));
        auto& out = object(ref).elements;
        out.reserve(count);
        out.insert(out.end(),x.begin(),x.begin()+cut);
        if (skip) out.insert(out.end(),x.begin()+cut+skip,x.end());
        else out.insert(out.end(),y.begin(),y.end());
        return ref;
    }

    Value memory_api(const Method& method, std::span<const Value> args) {
        const auto& name = method.name;
        if (method.type == "System.WeakReference" && method.signature.instance && !args.empty()) {
            auto& handle = object(args.front(),Item::Weak);
            if ((name == ".ctor" || name == "set_Target") && (args.size() == 2 || args.size() == 3)) {
                if (args.size() == 3 && args[2].integer()) fail("resurrection tracking is unsupported");
                if (args[1].kind != Kind::Ref) fail("invalid weak target");
                if (args[1].bits) object(args[1]);
                handle.weak = args[1];
                return {};
            }
            if (args.size() == 1) {
                if (name == "get_Target") return handle.weak;
                if (name == "get_IsAlive") return Value::i4(handle.weak.bits != 0);
                if (name == "get_TrackResurrection") return Value::i4(0);
            }
        }
        // This is a single-generation collector. Every collection visits
        // all objects. No objects are promoted to a fictitious generation.
        if (method.type == "System.GC" && !method.signature.instance) {
            if (name == "get_MaxGeneration" && args.empty()) return Value::i4(0);
            if (name == "KeepAlive" && args.size() == 1) return {};
            if (name == "GetGeneration" && args.size() == 1) {
                if (!args[0].bits) fault("System.ArgumentNullException","null GC target");
                object(args[0]);
                return Value::i4(0);
            }
            if (name == "GetTotalMemory" && args.size() == 1) {
                if (args[0].integer()) heap_.collect();
                return {result_.live_bytes,Kind::Long};
            }
            if ((name == "CollectionCount" && args.size() == 1) || (name == "Collect" && args.size() <= 1)) {
                const auto generation = args.empty() ? 0 : args[0].integer();
                if (generation < 0) fault("System.ArgumentOutOfRangeException","negative generation");
                if (name == "CollectionCount") return Value::i4(generation ? 0 : result_.collections);
                heap_.collect();
                return {};
            }
        }
        fail("unsupported managed member " + method.type + "::" + name);
    }

#include "collections.inc"
#include "arrays.inc"
#include "strings.inc"
#include "diagnostics.inc"
#include "dictionary.inc"
#include "files.inc"
#include "encoding.inc"
#include "convert.inc"
#include "paths.inc"
#include "filestream.inc"
#include "streams.inc"
#include "textstreams.inc"
#include "binary.inc"
#include "linq.inc"
#include "reflection.inc"
#include "enums.inc"
#include "async.inc"

    Value external(const Method& m, std::span<const Value> args, Byte constraint, const Context& context,
                   unsigned depth) {
        if (m.type == "System.Enum") return enum_api(m,args);
        if (m.type == "System.BitConverter") return bit_converter(m,args);
        if (m.type == "System.Convert") return convert_api(m,args);
        if (task_type(m.type)) return async_api(m,args,context,depth);
        if (m.type == "System.Collections.ObjectModel.ReadOnlyCollection`1" && !args.empty()) {
            const auto& list = object(args[0],Item::ErrorList).elements;
            if (m.name == "get_Count" && args.size() == 1) return Value::i4(list.size());
            if (m.name == "get_Item" && args.size() == 2) {
                if (args[1].bits >= list.size()) fault("System.ArgumentOutOfRangeException","invalid exception index");
                return list[args[1].bits];
            }
        }
        if (reflection_type(m.type) || (m.type == "System.Object" && m.name == "GetType"))
            return reflection_api(m,args,depth);
        if (m.type == "System.Linq.Enumerable") return linq_api(m,args,context,depth);
        if (m.type == enumerable_type || m.type == cursor_type || m.type == "System.Collections.IEnumerable" ||
            m.type == "System.Collections.IEnumerator") return cursor_api(m,args,depth);
        if (encoding_class(m.type)) return encoding_api(m,args);
        if (m.type == "System.IO.File") return file_api(m,args);
        if (m.type == "System.IO.TextReader" || m.type == "System.IO.TextWriter" ||
            text_stream_class(m.type) != Item::Instance) return text_stream_api(m,args);
        if (m.type == "System.IO.Stream" || m.type == "System.IO.MemoryStream" || m.type == "System.IO.FileStream")
            return stream_api(m,args);
        if (m.type == "System.IO.BinaryReader" || m.type == "System.IO.BinaryWriter") return binary_api(m,args);
        if (m.type == "System.IDisposable" && m.name == "Dispose" && args.size() == 1 && args[0].kind == Kind::Ref) {
            const auto tag = object(args[0]).tag;
            if (tag == Item::Cursor) return cursor_api(m,args,depth);
            if (tag == Item::Stream) return stream_api(m,args);
            if (object(args[0]).io) return text_stream_api(m,args);
            if (tag == Item::BinaryReader || tag == Item::BinaryWriter) return binary_api(m,args);
        }
        if (m.type == "System.IO.Path" || m.type == "System.IO.Directory") return path_api(m,args);
        if (m.type == "System.Array") return array_api(m,args,context);
        if (m.type == "System.Char" && !m.signature.instance) return char_api(m,args);
        if (m.type == "System.Text.StringBuilder") return builder_api(m,args);
        if (m.type == "System.Buffer") return buffer_api(m,args);
        if (m.type == list_name || array_list_type(m.type)) return list_api(m,args,context);
        if (m.type == dictionary_name) return dictionary_api(m,args,context);
        if (m.type == pair_name) return pair_api(m,args,context);
        if (m.type == "System.StringComparer" && !m.signature.instance && args.empty() &&
            (m.name == "get_Ordinal" || m.name == "get_OrdinalIgnoreCase")) {
            const auto comparer = allocate(Item::StringComparer);
            object(comparer).version = m.name == "get_OrdinalIgnoreCase";
            return comparer;
        }
        if (m.type == list_iterator || m.type == dictionary_iterator || (constraint == ValueType && m.type == "System.IDisposable" &&
            m.name == "Dispose")) return iterator_api(m,args);
        if (m.type == "System.GC" || m.type == "System.WeakReference") return memory_api(m,args);
        if (m.type == "System.Delegate" || m.type == "System.MulticastDelegate") return delegate_api(m,args);
        const auto& type = m.type;
        const auto& name = m.name;
        const auto kind = primitive(type);
        if (!exception_base(type).empty() && m.signature.instance && !args.empty()) {
            auto& error = object(args[0]);
            if (name == ".ctor" && args.size() <= 3) {
                if (error.tag == Item::Instance &&
                    assemblies_.assignable(classes_.at(error.type-1).type(),{Class,0,m.owner,m.image})) {
                    install_exception(args[0],type);
                } else if (error.tag != Item::Exception) fail("invalid exception constructor target");
                if (args.size() >= 2 && args[1].bits) {
                    const auto& message = object(args[1],Item::Text).text;
                    heap_.grow(args[0],message.size()*sizeof(char16_t));
                    error.text = message;
                } else {
                    error.text = widen("Exception of type '" + exception_name(error) + "' was thrown.");
                    heap_.grow(args[0],error.text.size()*sizeof(char16_t));
                }
                if (args.size() == 3) {
                    if (args[2].kind != Kind::Ref ||
                        (args[2].bits && !object(args[2]).exception)) fail("invalid inner exception");
                    error.inner = args[2];
                }
                return {};
            }
            if (!error.exception) fail("invalid exception receiver");
            if (type == "System.AggregateException" && name == "get_InnerExceptions" &&
                args.size() == 1 && error.fields.contains(0)) return error.fields.at(0);
            if (name == "get_Message" && args.size() == 1) return text(error.text);
            if (name == "get_InnerException" && args.size() == 1) return error.inner;
            if (name == "GetBaseException" && args.size() == 1) return base_exception(args[0]);
            if (name == "ToString" && args.size() == 1) return text(diagnostic(args[0]));
            if (name == "get_StackTrace" && args.size() == 1) {
                if (error.exception->trace.empty()) return Value::ref();
                Text trace;
                append_trace(trace,error);
                return text(std::move(trace));
            }
        }
        if (type == "System.Runtime.CompilerServices.RuntimeHelpers" && name == "InitializeArray" && args.size() == 2) {
            initialize_array(args[0],args[1]);
            return {};
        }
        if (type == "System.Console" && (name == "WriteLine" || name == "Write") && !m.signature.instance) {
            if (!host_.write) fail("no managed stdout service");
            std::string message;
            if (args.size() == 1) message = narrow(format(args[0],m.signature.args[0].kind));
            if (args.size() > 1) message = narrow(composite(args));
            if (name == "WriteLine") message += "\r\n";
            progress();
            host_.write(message);
            return {};
        }
        if (integer_type(kind) && !m.signature.instance) {
            if (name == "Parse" && args.size() == 1) return *parse_integer(kind,args[0],true);
            if (name == "TryParse" && args.size() == 2 && m.signature.args[1].kind == ByRef &&
                m.signature.args[1].element == kind) {
                const auto parsed = parse_integer(kind,args[0]);
                store_ref(args[1],parsed.value_or(initial({kind})));
                return Value::i4(parsed.has_value());
            }
        }
        if (name == "ToString" && m.signature.instance && !args.empty() && args[0].address() &&
            (args.size() == 1 || (args.size() == 2 && m.signature.args[0].kind == String))) {
            const auto receiver = constraint ? constraint : kind;
            if (receiver == Class) fail("unsupported value type ToString");
            std::u16string_view spec;
            if (args.size() == 2 && args[1].bits) spec = object(args[1],Item::Text).text;
            return text(format(load_ref(args[0]),receiver,spec));
        }
        if (type == "System.String") return string_api(m,args);
        if (type == "System.Object" && name == ".ctor" && args.size() == 1) return {};
        if ((type == "System.Object" || type == "System.String") && name == "ToString" && args.size() == 1)
            return text(format(args[0]));
        if (type == "System.Math" && (name == "Min" || name == "Max") && args.size() == 2) {
            const bool less = compare(0x32,args[0],args[1]);
            return args[less == (name == "Max")];
        }
        fail("unsupported managed member " + type + "::" + name);
    }

#include "marshal.inc"

    Value call(const Method& m, std::vector<Value> incoming, unsigned depth,
               Byte constraint = 0, const Context& context = {}) {
        std::size_t ip = 0;
        try {
            if (depth >= 256) fail("managed recursion depth limit");
            // Includes argument vectors waiting for type initialization,
            // external methods and multicast calls before a frame exists.
            Heap::Roots incoming_roots(heap_,[&] {
                for (auto v : incoming) heap_.trace(v);
            });
            if (context.method.size() != m.signature.arity) fail("generic method arity mismatch");
            if (incoming.size() != m.signature.args.size()+m.signature.instance) fail("method argument count");
            ++result_.methods;
            if (m.flags & 0x400) fail("abstract method invocation");
            if (m.name == "Invoke" && m.signature.instance && incoming.front().kind == Kind::Ref &&
                object(incoming.front()).tag == Item::Delegate)
                return invoke_delegate(m,incoming,context,depth);
            if ((m.token >> 24) == 6 && m.name != ".cctor" && (!m.signature.instance || m.name == ".ctor"))
                initialize(class_id(*m.image,m.owner,context.owner),false,depth);
            if (!m.dll.empty()) return native(m,incoming);
            if ((m.token >> 24) == 10) return external(m,incoming,constraint,context,depth);
            const auto& body = bodies_.try_emplace(&m,m,decode_budget_).first->second;
            const auto frame_id = ++next_frame_;
            const auto slots = incoming.size() + m.locals.size() + m.max_stack;
            if (!frame_id || frame_slots_+slots > (1u << 20)) fail("managed frame limit");
            // Frame IDs increase monotonically. Nested calls can add and
            // remove later frames without invalidating this iterator.
            const auto frame = frames_.try_emplace(frames_.end(),frame_id);
            auto& current = frame->second;
            current.args = std::move(incoming);
            frame_slots_ += slots;
            struct Scope {
                Machine& machine;
                decltype(frames_)::iterator frame;
                Va slots;
                ~Scope() {
                    machine.frames_.erase(frame);
                    machine.frame_slots_ -= slots;
                }
            } scope{*this,frame,slots};
            current.method = &m;
            current.locals.reserve(m.locals.size());
            for (const auto& t : m.locals) current.locals.push_back(initial(context.bind(t)));
            if (!m.clauses.empty()) {
                current.filter = [&](const Clause& clause, Value object) {
                    std::size_t offset = clause.value;
                    return evaluate(m,body,current,frame_id,depth,context,offset,&clause,object).bits != 0;
                };
            }
            return evaluate(m,body,current,frame_id,depth,context,ip,nullptr,{});
        } catch (const Error& e) {
            throw std::runtime_error("managed method 0x" + hex(m.token) + " IL_" + hex(ip,4) + ": " + e.what());
        }
    }

    Value exception(std::string_view type, std::string_view message) {
        const auto ref = allocate(Item::Exception);
        auto& item = object(ref);
        install_exception(ref,type);
        item.text = widen(message);
        heap_.grow(ref,item.text.size()*sizeof(char16_t));
        return ref;
    }
    Raised search(Value object, Token method, Word offset, bool preserve) {
        // ECMA-335 I.12.4.2. Search across the still-live callers before
        // running a single cleanup. A filter sees its original locals and
        // a separate evaluation stack. A throw escaping it means no match.
        Raised event{object,method,offset};
        Heap::Roots searching(heap_,[&] { heap_.trace(object); });
        for (auto it = frames_.rbegin(); it != frames_.rend() && it->first > search_floor_; ++it) {
            auto& frame = it->second;
            capture_frame(object,it->first,frame,!preserve);
            preserve = true;
            for (const auto& c : frame.method->clauses) {
                if (!c.protects(frame.ip)) continue;
                if (c.kind == Clause::Catch) {
                    if (!matches(object,resolve_type(*frame.method->image,c.value,{}))) continue;
                } else if (c.kind == Clause::Filter) {
                    SearchScope scope(*this);
                    bool match{};
                    try {
                        match = frame.filter(c,object);
                    } catch (const Signal&) {
                    } catch (const Raised&) {
                    }
                    if (!match) continue;
                } else continue;
                event.target_frame = it->first;
                event.target = &c;
                return event;
            }
        }
        return event;
    }

    Value evaluate(const Method& m, const DecodedBody& body, Frame& current, Word frame_id, unsigned depth,
                   const Context& context, std::size_t& ip, const Clause* filter, Value exception_object) {
        auto& sites = descriptors(*m.image,context);
        std::size_t position = ip;
        auto& args = current.args;
        auto& locals = current.locals;
        std::vector<Value> stack;
        // Tiny method headers imply eight slots. Cap the initial allocation
        // for fat headers, whose declared limit can far exceed actual use.
        stack.reserve(std::min<std::size_t>(m.max_stack,8));
        auto pop = [&]() {
            if (stack.empty()) fail("evaluation stack underflow");
            const auto top = stack.back();
            stack.pop_back();
            return top;
        };
        auto push = [&](Value value) {
            if (stack.size() >= m.max_stack) fail("evaluation stack overflow");
            stack.push_back(value);
        };
        auto branch = [&](std::int64_t relative) {
            const auto target = static_cast<std::int64_t>(position)+relative;
            if (target < 0 || !body.starts(static_cast<std::size_t>(target)))
                fail("invalid branch target");
            position = static_cast<std::size_t>(target);
        };

        // A transfer can suspend for several nested cleanup clauses.
        // A leave within cleanup nests another transfer. A new exception
        // leaving that cleanup replaces the old transfer.
        struct Transfer {
            Word destination{};
            std::optional<Raised> exception;
            std::vector<const Clause*> cleanup;
            std::size_t next{};
        };
        std::vector<Transfer> pending;
        std::map<const Clause*,Value> caught;
        // A store may suspend for a .cctor, or newobj for the constructor.
        // Keep the popped source/receiver alive until the operation retires.
        Value suspended;
        Heap::Roots evaluating(heap_,[&] {
            for (auto v : stack) heap_.trace(v);
            for (const auto& [clause,value] : caught) heap_.trace(value);
            for (const auto& transfer : pending)
                if (transfer.exception) heap_.trace(transfer.exception->object);
            heap_.trace(suspended);
        });
        bool advance = false;
        auto transfer = [&](Word destination, std::optional<Raised> event) {
            while (!pending.empty()) {
                const auto& prior = pending.back();
                if (prior.next && prior.cleanup[prior.next-1]->handles(destination)) break;
                pending.pop_back();
            }
            std::erase_if(caught,[&](const auto& entry) { return !entry.first->handles(destination); });
            Transfer work{destination,event,{},0};
            for (const auto& c : m.clauses) {
                if (c.protects(ip) && !c.protects(destination) &&
                    (c.kind == Clause::Finally || (event && c.kind == Clause::Fault)))
                    work.cleanup.push_back(&c);
            }
            pending.push_back(std::move(work));
            advance = true;
        };
        auto propagate = [&](const Raised& event) {
            transfer(event.target_frame == frame_id ? event.target->handler : UINT32_MAX,event);
        };
        if (filter) push(exception_object);
        Type constraint_type{};
        Byte constrained{};
        while (advance || position < m.code.size()) {
            if (advance) {
                advance = false;
                constrained = 0;
                stack.clear();
                auto& work = pending.back();
                if (work.next < work.cleanup.size()) {
                    position = work.cleanup[work.next++]->handler;
                } else {
                    if (work.destination == UINT32_MAX) throw *work.exception;
                    position = work.destination;
                    if (work.exception) {
                        caught[work.exception->target] = work.exception->object;
                        push(work.exception->object);
                    }
                    pending.pop_back();
                }
            }
            ip = position;
            if (!filter) current.ip = ip;
            if (filter && ip >= filter->handler) fail("filter falls through without endfilter");
            try {
                if (result_.instructions >= budget_) fail("managed instruction limit reached");
                suspended = {};
                if (heap_.due()) heap_.collect();
                ++result_.instructions;
                if (!(result_.instructions & 1023)) progress();
                const auto ins = body.at(m.code,ip);
                position = ins.next;
                auto op = ins.op;
                const auto operand = static_cast<Word>(ins.operand);
                if (op >= 2 && op <= 5) { push(copy(slot(args,op-2))); continue; }
                if (op >= 6 && op <= 9) { push(copy(slot(locals,op-6))); continue; }
                if (op >= 10 && op <= 13) { assign(slot(locals,op-10),pop()); continue; }
                if (op >= 0x15 && op <= 0x1e) { push(Value::i4(op-0x16)); continue; }
                if (op >= 0x2b && op <= 0x44) {
                    const bool short_form = op < 0x38;
                    const auto delta = short_form ? static_cast<std::int8_t>(operand) :
                                                   std::bit_cast<std::int32_t>(operand);
                    if (!short_form) op -= 13;
                    bool take = op == 0x2b;
                    if (op == 0x2c || op == 0x2d) take = !!pop().bits == (op == 0x2d);
                    if (op >= 0x2e) {
                        const auto rhs = pop(), lhs = pop();
                        take = compare(op,lhs,rhs);
                    }
                    if (take) branch(delta);
                    continue;
                }
                if (op >= 0x46 && op <= 0x50) {
                    constexpr Byte kinds[]{I1,U1,I2,U2,I4,U4,I8,NativeInt,R4,R8,Object};
                    const auto v = load_ref(pop());
                    push(op == 0x50 ? v : convert(v,kinds[op-0x46]));
                    continue;
                }
                if ((op >= 0x51 && op <= 0x57) || op == 0xdf) {
                    constexpr Byte kinds[]{Object,I1,I2,I4,I8,R4,R8};
                    const auto v = pop(), address = pop();
                    if (v.address()) fail("storing a managed address");
                    if (address.kind == Kind::Element && op == 0x51) {
                        store_reference(Value::ref(address.bits>>32),Value::i4(address.bits),v);
                    } else {
                        auto kind = op == 0xdf ? Byte{NativeInt} : kinds[op-0x51];
                        if (address.kind == Kind::Element)
                            kind = store_kind(storage_kind(object(Value::ref(address.bits>>32)).content),kind);
                        store_ref(address,op == 0x51 ? v : convert(v,kind));
                    }
                    continue;
                }
                if (op >= 0x58 && op <= 0x64) {
                    const auto rhs = pop(), lhs = pop();
                    push(arithmetic(op,lhs,rhs));
                    continue;
                }
                if (op >= 0x67 && op <= 0x6e) {
                    constexpr Byte conversions[]{I1,I2,I4,I8,R4,R8,U4,U8};
                    push(convert(pop(),conversions[op-0x67]));
                    continue;
                }
                if ((op >= 0x82 && op <= 0x8b) || (op >= 0xb3 && op <= 0xba) || op == 0xd4 || op == 0xd5) {
                    push(checked_conversion(op,pop()));
                    continue;
                }
                if (op >= 0xd6 && op <= 0xdb) {
                    const auto rhs = pop(), lhs = pop();
                    push(checked_arithmetic(op,lhs,rhs));
                    continue;
                }
                if (op >= 0x90 && op <= 0x9a) {
                    const auto index = pop(), array = pop();
                    const auto& source = object(array,Item::Sequence);
                    auto value = source.get(checked_index(source,index));
                    constexpr Byte kinds[]{I1,U1,I2,U2,I4,U4,I8,NativeInt,R4,R8,Object};
                    if (op != 0x9a) value = convert(value,kinds[op-0x90]);
                    push(value);
                    continue;
                }
                if (op >= 0x9b && op <= 0xa2) {
                    auto value = pop();
                    const auto index = pop(), array = pop();
                    constexpr Byte kinds[]{NativeInt,I1,I2,I4,I8,R4,R8,Object};
                    if (op == 0xa2) store_reference(array,index,value);
                    else {
                        auto& target = object(array,Item::Sequence);
                        const auto offset = checked_index(target,index);
                        const auto kind = store_kind(storage_kind(target.content),kinds[op-0x9b]);
                        array_assign(target,offset,convert(value,kind));
                    }
                    continue;
                }
                switch (op) {
                case 0x00: break;
                case 0x0e: case 0xfe09: push(copy(slot(args,operand))); break;
                case 0x0f: case 0x12: case 0xfe0a: case 0xfe0d: {
                    const bool local = op == 0x12 || op == 0xfe0d;
                    const auto index = operand;
                    slot(local ? locals : args,index);
                    push(Value::address(local ? Kind::Local : Kind::Argument,frame_id,index));
                    break;
                }
                case 0x10: case 0xfe0b: assign(slot(args,operand),pop()); break;
                case 0x11: case 0xfe0c: push(copy(slot(locals,operand))); break;
                case 0x13: case 0xfe0e: assign(slot(locals,operand),pop()); break;
                case 0x14: push(Value::ref()); break;
                case 0x1f: push(Value::i4(static_cast<std::int8_t>(operand))); break;
                case 0x20: push(Value::i4(operand)); break;
                case 0x21: case 0x23: {
                    push({ins.operand,op == 0x21 ? Kind::Long : Kind::Float});
                    break;
                }
                case 0x22: push(Value::fp(std::bit_cast<float>(operand))); break;
                case 0x25: { const auto v = pop(); push(v); push(copy(v)); break; }
                case 0x26: pop(); break;
                case 0x28: case 0x6f: case 0x73: case 0xfe06: case 0xfe07: {
                    auto& site = resolve_method(sites,*m.image,operand,context);
                    const auto& target = *site.target;
                    // Virtual dispatch can substitute the receiver's owner
                    // arguments. Keep that change private to this invocation.
                    Context dispatch;
                    const bool dynamic = op == 0x6f || op == 0xfe07;
                    if (dynamic) dispatch = site.bound;
                    const auto& next = dynamic ? dispatch : site.bound;
                    if (op == 0xfe06 || op == 0xfe07) {
                        if (op == 0xfe07 && !target.signature.instance) fail("ldvirtftn of static method");
                        const auto self = op == 0xfe07 ? pop() : Value::ref();
                        const auto& fn = op == 0xfe07 ? virtual_method(target,self,dispatch,&site) : target;
                        push(pointer(fn,next,self));
                        break;
                    }
                    const bool create = op == 0x73;
                    if (create && (!target.signature.instance || target.name != ".ctor")) fail("invalid constructor");
                    if (op == 0x6f && !target.signature.instance) fail("callvirt of static method");
                    const auto n = target.signature.args.size() + (target.signature.instance && !create);
                    if (n > stack.size()) fail("call stack underflow");
                    std::vector<Value> actual(stack.end()-n,stack.end());
                    stack.resize(stack.size()-n);
                    Value self;
                    if (create) {
                        if (auto invoke = target.image->delegate(target.owner,next.owner.size())) {
                            push(bind_delegate(target,*invoke,next,actual));
                            break;
                        }
                        if ((target.owner >> 24) == 2) {
                            if (target.image->cell(2,target.owner & 0xffffff,0) & 0x80) fail("cannot instantiate abstract class");
                            const auto id = class_id(*target.image,target.owner,next.owner);
                            if (target.image->record(target.owner)) {
                                // newobj on a value type invokes .ctor on
                                // temporary addressable storage and pushes
                                // its value, not an object reference.
                                const auto tmp = allocate(Item::Box);
                                heap_.grow(tmp,sizeof(Value));
                                object(tmp).elements.push_back({0,Kind::Record,id});
                                self = Value::address(Kind::Box,tmp.bits,0);
                            } else self = allocate(Item::Instance,id);
                        } else if (target.type == "System.String") {
                            push(make_string(target,actual));
                            break;
                        } else if (target.type == "System.Text.StringBuilder") self = allocate(Item::Builder);
                        else if (encoding_class(target.type)) self = allocate(Item::Encoding);
                        else if (target.type == completion_source) self = allocate(Item::CompletionSource);
                        else if (target.type == "System.IO.MemoryStream" || target.type == "System.IO.FileStream")
                            self = allocate(Item::Stream);
                        else if (const auto tag = text_stream_class(target.type); tag != Item::Instance)
                            self = allocate(tag);
                        else if (target.type == "System.IO.BinaryReader") self = allocate(Item::BinaryReader);
                        else if (target.type == "System.IO.BinaryWriter") self = allocate(Item::BinaryWriter);
                        else if (!exception_base(target.type).empty()) self = exception(target.type,{});
                        else if (target.type == "System.WeakReference") self = allocate(Item::Weak);
                        else if (target.type == array_list_name) {
                            self = allocate(Item::List,array_list_tag);
                            object(self).content = {Object};
                        } else if (target.type == list_name && next.owner.size() == 1) {
                            self = allocate(Item::List);
                            object(self).content = assemblies_.definition(next.owner[0]);
                        } else if (target.type == dictionary_name && next.owner.size() == 2) {
                            self = allocate(Item::Dictionary);
                            heap_.grow(self,sizeof(DictionaryData));
                            auto& item = object(self);
                            item.content = assemblies_.definition(next.owner[0]);
                            item.dictionary = std::make_unique<DictionaryData>();
                            item.dictionary->value = assemblies_.definition(next.owner[1]);
                        } else if (target.type == pair_name && next.owner.size() == 2) {
                            const auto tmp = allocate(Item::Box);
                            heap_.grow(tmp,sizeof(Value));
                            object(tmp).elements.push_back(initial({ValueType,0,target.owner,target.image}));
                            self = Value::address(Kind::Box,tmp.bits,0);
                        } else fail("unsupported external constructor " + target.type);
                        suspended = self;
                        actual.insert(actual.begin(),self);
                    } else if (op == 0x6f) {
                        if (constrained) {
                            if (!actual.front().address()) fail("constrained call requires a managed address");
                            if (constrained == ValueType && enumeration(constraint_type)) {
                                actual.front() = reflection_box(load_ref(actual.front()),constraint_type);
                                constrained = 0;
                            } else if (constrained == Class || constrained == String || constrained == Object) {
                                actual.front() = load_ref(actual.front());
                                object(actual.front());
                            }
                        } else object(actual.front());
                    }
                    const Method* resolved = &target;
                    const bool get_type = target.type == "System.Object" && target.name == "GetType";
                    if (op == 0x6f && constrained == ValueType && !get_type) {
                        auto& record = dereference(actual.front());
                        if (!iterator_value(record)) resolved = &virtual_method(target,storage(record),dispatch,&site);
                    } else if (op == 0x6f && !get_type && actual.front().kind == Kind::Ref) {
                        auto& receiver = object(actual.front());
                        const auto tag = receiver.tag;
                        if (tag == Item::Instance) resolved = &virtual_method(target,actual.front(),dispatch,&site);
                        else if (tag == Item::Box && receiver.content.kind == ValueType &&
                                 !enumeration(receiver.content)) {
                            resolved = &virtual_method(target,storage(receiver.elements.at(0)),dispatch,&site);
                            actual.front() = Value::address(Kind::Box,actual.front().bits,0);
                        } else if ((target.token >> 24) == 6 && (tag != Item::Delegate || target.name != "Invoke"))
                            fail("virtual receiver type mismatch");
                    }
                    const auto value = call(*resolved,std::move(actual),depth+1,constrained,next);
                    constrained = 0;
                    if (create) push(self.address() ? load_ref(self) : self);
                    else if (target.signature.result.kind != Void) push(value);
                    break;
                }
                case 0x2a: {
                    const auto value = m.signature.result.kind == Void ? Value{} : pop();
                    if (filter || !pending.empty()) fail("ret inside filter or cleanup");
                    if (!stack.empty()) fail("nonempty stack on return");
                    if (value.address() != (m.signature.result.kind == ByRef)) fail("invalid byref return type");
                    if ((value.kind == Kind::Local || value.kind == Kind::Argument) && value.bits >> 32 == frame_id)
                        fail("escaping frame address");
                    return value;
                }
                case 0x45: {
                    const auto index = pop().bits;
                    if (index < operand) branch(body.displacement(m.code,ip+5+index*4));
                    break;
                }
                case 0x65: case 0x66: {
                    const auto value = pop();
                    if (op == 0x65 && value.kind == Kind::Float) push(Value::fp(-value.real()));
                    else push(value.resized(op == 0x65 ? 0-value.bits : ~value.bits));
                    break;
                }
                case 0x72: {
                    const auto token = operand;
                    const LocalToken key{m.image,token};
                    if (!literals_.contains(key)) literals_[key] = text(m.image->user_string(token));
                    push(literals_.at(key));
                    break;
                }
                case 0x74: case 0x75: {
                    const auto type = resolve_type(sites,*m.image,operand,context);
                    const auto value = pop();
                    if (!value.bits || matches(value,type)) push(value);
                    else if (op == 0x75) push(Value::ref());
                    else fault("System.InvalidCastException","invalid managed cast");
                    break;
                }
                case 0x76: {
                    const auto value = pop();
                    value.integer(); // conv.r.un accepts only integral stack types
                    push(Value::fp(static_cast<double>(value.bits)));
                    break;
                }
                case 0x70: case 0x71: case 0x81: case 0xfe15: {
                    const auto type = resolve_type(sites,*m.image,operand,context);
                    if (op == 0xfe15) store_ref(pop(),initial(type));
                    else if (op == 0x71) push(copy(load_ref(pop())));
                    else {
                        const auto value = op == 0x70 ? copy(load_ref(pop())) : pop();
                        if (value.address()) fail("storing a managed address");
                        store_ref(pop(),value);
                    }
                    break;
                }
                case 0x7a: {
                    const auto value = pop();
                    if (value.kind != Kind::Ref) fail("throw requires an object");
                    if (!value.bits) fault("System.NullReferenceException","throw null");
                    if (!object(value).exception) fail("throw requires a managed exception");
                    throw Signal{value,{},{}};
                }
                case 0xfe1a: {
                    const Clause* active{};
                    for (const auto& [clause,value] : caught)
                        if (clause->handles(ip) && (!active || active->handler < clause->handler)) active = clause;
                    if (!active) fail("rethrow outside catch");
                    throw Signal{caught.at(active),{},{},true};
                }
                case 0xfe11: {
                    if (!filter || position != filter->handler) fail("endfilter outside filter");
                    const auto accepted = pop();
                    if (accepted.kind != Kind::Int || accepted.bits > 1 || !stack.empty())
                        fail("invalid filter result");
                    return accepted;
                }
                case 0xdc: {
                    if (pending.empty() || !pending.back().next || !stack.empty() ||
                        !pending.back().cleanup[pending.back().next-1]->handles(ip))
                        fail("endfinally outside cleanup");
                    advance = true;
                    break;
                }
                case 0xdd: case 0xde: {
                    if (filter) fail("leave inside filter");
                    const auto delta = op == 0xde ? static_cast<std::int8_t>(operand) :
                                                   std::bit_cast<std::int32_t>(operand);
                    branch(delta);
                    transfer(static_cast<Word>(position),{});
                    break;
                }
                case 0x7b: case 0x7c: case 0x7d: case 0x7e: case 0x7f: case 0x80: {
                    const auto token = operand;
                    if (op == 0x7e && (token>>24) == 10 && !sites.fields.contains(token)) {
                        if (auto it = sites.constants.find(token); it != sites.constants.end()) {
                            push(it->second ? Value::i4(*it->second) : text({}));
                            break;
                        }
                        auto constant = [&](std::optional<Word> value) {
                            heap_.keep(64);
                            sites.constants.emplace(token,value);
                            push(value ? Value::i4(*value) : text({}));
                        };
                        const auto name = m.image->string(m.image->cell(10,token&0xffffff,1));
                        const auto path_char = path_field(name);
                        if (name == "Empty" || name == "IsLittleEndian" || path_char) {
                            const auto [image,field] = assemblies_.field(*m.image,token);
                            if ((field>>24) == 10) {
                                const auto owner = image->type_name(image->member_parent(field));
                                const auto signature = image->blob(image->cell(10,field&0xffffff,2));
                                if (name == "Empty" && owner == "System.String") {
                                    if (signature.size() != 2 || signature[0] != 6 || signature[1] != String)
                                        fail("invalid String.Empty field");
                                    constant(std::nullopt);
                                    break;
                                }
                                if (name == "IsLittleEndian" && owner == "System.BitConverter") {
                                    if (signature.size() != 2 || signature[0] != 6 || signature[1] != Boolean)
                                        fail("invalid BitConverter.IsLittleEndian field");
                                    constant(1);
                                    break;
                                }
                                if (path_char && owner == "System.IO.Path") {
                                    if (signature.size() != 2 || signature[0] != 6 || signature[1] != Char)
                                        fail("invalid Path character field");
                                    constant(*path_char);
                                    break;
                                }
                            }
                        }
                    }
                    const bool shared = op >= 0x7e, store = op == 0x7d || op == 0x80;
                    const auto value = store ? pop() : Value{};
                    suspended = value;
                    const auto receiver = shared ? Value{} : pop();
                    auto& field = resolve_field(sites,*m.image,token,shared,context);
                    const auto ref = field_address(field,receiver,depth);
                    if (value.address()) fail("storing a managed address");
                    if (store) assign(dereference(ref),value);
                    else push(op == 0x7c || op == 0x7f ? ref : copy(dereference(ref)));
                    break;
                }
                case 0x8c: {
                    const auto type = resolve_type(sites,*m.image,operand,context);
                    const auto v = pop();
                    if (v.kind == Kind::Ref) { push(v); break; }
                    if (v.address() || v.kind == Kind::Function) fail("cannot box a managed address");
                    if (type.kind == ValueType && (v.kind != initial(type).kind || v.shape != initial(type).shape))
                        fail("invalid boxed value type");
                    const auto ref = allocate(Item::Box);
                    heap_.grow(ref,sizeof(Value));
                    object(ref).content = type;
                    object(ref).elements.push_back(v);
                    push(ref);
                    break;
                }
                case 0x8d: {
                    const auto type = resolve_type(sites,*m.image,operand,context);
                    push(sequence(static_cast<Va>(pop().integer()),type));
                    break;
                }
                case 0x8e: push({object(pop(),Item::Sequence).length(),Kind::Native}); break;
                case 0x8f: case 0xa3: case 0xa4: {
                    const auto type = resolve_type(sites,*m.image,operand,context);
                    const auto value = op == 0xa4 ? pop() : Value{};
                    const auto index = pop(), array = pop();
                    auto& target = object(array,Item::Sequence);
                    const auto offset = checked_index(target,index);
                    if (!assemblies_.same(target.content,type)) fault("System.ArrayTypeMismatchException","array type mismatch");
                    if (op == 0x8f) push(Value::address(Kind::Element,array.bits,static_cast<Word>(offset)));
                    else if (op == 0xa3) push(copy(target.get(offset)));
                    else {
                        if (value.address()) fail("storing a managed address");
                        if (reference_type(type)) store_reference(array,index,value);
                        else array_assign(target,offset,value);
                    }
                    break;
                }
                case 0x79: case 0xa5: {
                    const auto type = resolve_type(sites,*m.image,operand,context);
                    const auto ref = pop();
                    if (op == 0xa5 && reference_type(type)) {
                        if (!matches(ref,type)) fault("System.InvalidCastException","invalid managed cast");
                        push(ref);
                        break;
                    }
                    auto& boxed = object(ref);
                    if (boxed.tag != Item::Box || !assemblies_.same(boxed.content,type))
                        fault("System.InvalidCastException","invalid unbox type");
                    push(op == 0x79 ? Value::address(Kind::Box,ref.bits,0) : copy(boxed.elements.at(0)));
                    break;
                }
                case 0xd0: {
                    const auto token = operand;
                    if ((token>>24) == 1 || (token>>24) == 2 || (token>>24) == 27) {
                        const auto ref = type_object(resolve_type(sites,*m.image,token,context));
                        push({ref.bits,Kind::Handle,1});
                        break;
                    }
                    if ((token >> 24) != 4) fail("unsupported ldtoken operand");
                    // A previously assigned slot already validated the FieldDef.
                    if (!field_ids_.contains({m.image,token})) m.image->owner(token);
                    push({field_id(*m.image,token),Kind::Handle});
                    break;
                }
                case 0xd1: push(convert(pop(),U2)); break;
                case 0xd2: push(convert(pop(),U1)); break;
                case 0xd3: push(convert(pop(),NativeInt)); break;
                case 0xe0: push(convert(pop(),NativeUInt)); break;
                case 0xfe16: // constrained. type, immediately followed by callvirt
                    constraint_type = resolve_type(sites,*m.image,operand,context);
                    constrained = constraint_type.kind;
                    if (!constrained || position >= m.code.size() || body.at(m.code,position).op != 0x6f)
                        fail("invalid constrained prefix");
                    break;
                case 0xfe01: case 0xfe02: case 0xfe03: case 0xfe04: case 0xfe05: {
                    constexpr Byte match[]{0x2e,0x30,0x35,0x32,0x37};
                    const auto b = pop(), a = pop();
                    push(Value::i4(compare(match[op-0xfe01],a,b)));
                    break;
                }
                default: fail("unsupported CIL opcode 0x" + hex(op,2));
                }
            } catch (const Signal& signal) {
                if (filter) throw;
                const auto ref = signal.object.bits ? signal.object : exception(signal.type,signal.message);
                propagate(search(ref,m.token,static_cast<Word>(ip),signal.preserve));
            } catch (const Raised& event) {
                if (filter) throw;
                propagate(event);
            }
        }
        fail("method falls through without ret");
    }

public:
    Machine(const Memory& memory, Va base, Word size, PeDirectory cli, Va budget, const Host& host)
        : program_(memory,base,size,cli),assemblies_(memory,program_,host,[this] { progress(); }),
          host_(host),budget_(budget) {}

    Result run(std::span<const std::string> arguments) {
        Heap::Roots globals(heap_,[&] {
            for (const auto& [token,value] : literals_) heap_.trace(value);
            for (const auto& [type,value] : empty_arrays_) heap_.trace(value);
            heap_.trace(empty_text_);
            for (const auto& [codec,value] : encodings_) heap_.trace(value);
            for (const auto& [key,value] : reflection_) heap_.trace(value);
            for (auto saved : ready_) heap_.trace(saved);
            for (const auto& type : classes_) {
                heap_.trace(type.failed);
                for (const auto& [field,value] : type.fields) heap_.trace(value);
            }
            for (const auto& [id,frame] : frames_) {
                for (auto v : frame.args) heap_.trace(v);
                for (auto v : frame.locals) heap_.trace(v);
            }
        });
        const auto& entry = program_.method(program_.entry());
        const auto& sig = entry.signature;
        if (sig.instance || sig.arity || (sig.result.kind != Void && sig.result.kind != I4 && sig.result.kind != U4) ||
            (!sig.args.empty() && (sig.args.size() != 1 || sig.args[0].kind != Vector || sig.args[0].element != String)))
            fail("invalid managed Main signature");
        std::vector<Value> args;
        if (!sig.args.empty()) {
            const auto ref = sequence(arguments.size(),{String});
            for (std::size_t i = 0; i < arguments.size(); ++i)
                object(ref).elements[i] = text(widen(arguments[i]));
            args.push_back(ref);
        }
        auto unhandled = [&](const Raised& event) {
            const auto& item = object(event.object);
            const auto name = exception_name(item);
            return std::runtime_error("managed method 0x" + hex(event.method) + " IL_" + hex(event.offset,4) +
                                      ": unhandled " + name + ": " + narrow(item.text));
        };
        Value returned;
        try {
            returned = call(entry,std::move(args),0);
        } catch (const Raised& event) {
            throw unhandled(event);
        } catch (const Signal& signal) {
            // Main's type initializer can fail before the entry frame exists.
            const auto ref = signal.object.bits ? signal.object : exception(signal.type,signal.message);
            throw unhandled({ref,entry.token,0});
        }
        if (sig.result.kind != Void && returned.kind != Kind::Int) fail("invalid Main result");
        result_.exit_code = static_cast<Word>(returned.bits);
        progress();
        return result_;
    }
};

} // namespace

Result execute(const Memory& memory, Va base, Word size, PeDirectory cli,
               std::span<const std::string> arguments, Va budget, const Host& host) {
    return Machine(memory,base,size,cli,budget,host).run(arguments);
}

} // namespace transmute::win64::managed
