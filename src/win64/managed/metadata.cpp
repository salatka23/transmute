#include "win64/managed/metadata.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <iomanip>
#include <sstream>

namespace transmute::win64::managed::detail {

[[noreturn]] void fail(std::string_view message) {
    throw Error("CLI " + std::string(message));
}

std::string hex(Va value, unsigned digits) {
    std::ostringstream s;
    s << std::hex << std::setw(digits) << std::setfill('0') << value;
    return s.str();
}

Bytes range(Bytes bytes, std::size_t offset, std::size_t size) {
    if (offset > bytes.size() || size > bytes.size()-offset) fail("truncated metadata or CIL");
    return bytes.subspan(offset,size);
}

Byte Reader::byte() {
    if (pos >= bytes.size()) fail("truncated metadata or CIL");
    return bytes[pos++];
}

Word Reader::number(unsigned size) {
    Word value = 0;
    for (unsigned i = 0; i < size; ++i) value |= Word{byte()} << (8*i);
    return value;
}

Word Reader::compressed() {
    const auto first = byte();
    if (!(first & 0x80)) return first;
    if (!(first & 0x40)) return ((first & 63) << 8) | byte();
    if (first & 0x20) fail("invalid compressed integer");
    Word result = first & 31;
    for (unsigned i = 0; i < 3; ++i) result = (result << 8) | byte();
    return result;
}

namespace {

// Physical schemas for executable CLI metadata, ECMA-335 II.22 and II.24.
// Direct indexes name their table. Coded indexes choose a tag width and a
// set of tables whose *largest* row count determines the encoded width.
enum Column : Byte {
    Short = 64, Long, Text, Guid, Blob, TypeRef, Constant, Attribute, Marshal, Security,
    Parent, Semantics, MethodRef, Forwarded, Implementation, AttributeType, Scope, GenericOwner
};
struct Schema { Byte fields[9]; };
constexpr Schema schema[]{
    {{Short,Text,Guid,Guid,Guid}}, {{Scope,Text,Text}}, {{Long,Text,Text,TypeRef,4,6}},
    {{4}}, {{Short,Text,Blob}}, {{6}}, {{Long,Short,Short,Text,Blob,8}}, {{8}},
    {{Short,Short,Text}}, {{2,TypeRef}}, {{Parent,Text,Blob}}, {{Short,Constant,Blob}},
    {{Attribute,AttributeType,Blob}}, {{Marshal,Blob}}, {{Short,Security,Blob}},
    {{Short,Long,2}}, {{Long,4}}, {{Blob}}, {{2,20}}, {{20}}, {{Short,Text,TypeRef}},
    {{2,23}}, {{23}}, {{Short,Text,Blob}}, {{Short,6,Semantics}}, {{2,MethodRef,MethodRef}},
    {{Text}}, {{Blob}}, {{Short,Forwarded,Text,26}}, {{Long,4}}, {{Long,Long}}, {{Long}},
    {{Long,Short,Short,Short,Short,Long,Blob,Text,Text}}, {{Long}}, {{Long,Long,Long}},
    {{Short,Short,Short,Short,Long,Blob,Text,Text,Blob}}, {{Long,35}}, {{Long,Long,Long,35}},
    {{Long,Text,Blob}}, {{Long,Long,Text,Text,Implementation}}, {{Long,Long,Text,Implementation}},
    {{2,2}}, {{Short,Short,GenericOwner,Text}}, {{MethodRef,Blob}}, {{42,TypeRef}}
};
static_assert(std::size(schema) == 45);

struct Coded { Byte bits, tables[22]; };
constexpr Coded codes[]{
    {2,{2,1,27}}, {2,{4,8,23}}, {5,{6,4,1,2,8,9,10,0,14,23,20,17,26,27,32,35,38,39,40,42,44,43}},
    {1,{4,8}}, {2,{2,6,32}}, {3,{2,1,26,6,27}}, {1,{20,23}}, {1,{6,10}}, {1,{4,6}},
    {2,{38,35,39}}, {3,{0,0,6,10}}, {2,{0,26,35,1}}, {1,{2,6}}
};

Token coded(Word value, Column column) {
    const auto& c = codes[column-TypeRef];
    const auto tag = value & ((1u << c.bits) - 1);
    const auto rid = value >> c.bits;
    if (!rid || rid > 0xffffff || tag >= std::size(c.tables) || !c.tables[tag])
        fail("bad coded index");
    return (Word{c.tables[tag]} << 24) | rid;
}

std::string ascii_z(Bytes text, std::size_t maximum) {
    const auto end = text.begin() + std::min(maximum,text.size());
    const auto zero = std::find(text.begin(),end,0);
    if (zero == end) fail("unterminated metadata name");
    return std::string(text.begin(),zero);
}

constexpr Word max_metadata = 64u << 20;
constexpr Word max_body = 16u << 20;

} // namespace

std::vector<Byte> Metadata::load(Word offset, Word length) const {
    if (offset > size_ || length > size_-offset) fail("RVA outside image");
    std::vector<Byte> bytes(length);
    if (length) memory_.read(base_+offset,bytes.data(),length);
    return bytes;
}

Metadata::Metadata(const Memory& memory, Va base, Word size, PeDirectory cli)
    : memory_(memory), base_(base), size_(size) {
    if (base > UINT64_MAX-size || !cli.rva || cli.size < 72 || cli.rva > size || cli.size > size-cli.rva)
        fail("invalid CLR directory");
    const auto header = load(cli.rva,72);
    Reader h{header};
    const auto cb = h.number(4);
    if (cb < 72 || cb > cli.size || h.number(2) != 2) fail("unsupported CLR header");
    h.number(2);
    const auto meta = h.number(4), length = h.number(4), flags = h.number(4);
    entry_ = h.number(4);
    if ((flags & 0x10) || !(flags & 1)) fail("mixed-mode or native CLI entry point is unsupported");
    if (flags & 2) fail("32-bit CLI executable requires WoW64");
    if (!meta || length > max_metadata) fail("invalid metadata size");
    data_ = load(meta,length);
    streams();
    tables();
    if ((entry_ >> 24) != 6 || !(entry_ & 0xffffff) || (entry_ & 0xffffff) > count(6))
        fail("invalid managed entry point token 0x" + hex(entry_));
}

void Metadata::streams() {
    Reader in{data_};
    if (in.number(4) != 0x424a5342) fail("invalid metadata signature");
    in.pos = 12;
    const auto length = in.number(4);
    if (length > data_.size() || (length & 3)) fail("invalid version length");
    in.pos += length;
    in.number(2);
    const auto count = in.number(2);
    if (count > 64) fail("excessive metadata streams");
    std::vector<std::pair<Word,Word>> ranges;
    for (Word i = 0; i < count; ++i) {
        const auto offset = in.number(4), size = in.number(4);
        const auto name = ascii_z(in.bytes.subspan(in.pos),32);
        in.pos += (name.size()+4) & ~std::size_t{3};
        const auto bytes = range(data_,offset,size);
        if (offset & 3) fail("unaligned metadata stream");
        if (size) ranges.emplace_back(offset,offset+size);
        Bytes* stream = nullptr;
        if (name == "#~" || name == "#-") stream = &tables_;
        else if (name == "#Strings") stream = &strings_;
        else if (name == "#US") stream = &users_;
        else if (name == "#Blob") stream = &blobs_;
        if (stream) {
            if (stream->data()) fail("duplicate metadata stream");
            *stream = bytes;
        }
    }
    std::sort(ranges.begin(),ranges.end());
    for (const auto& [start,end] : ranges) {
        if (start < in.pos) fail("overlapping metadata streams");
        in.pos = end;
    }
    if (tables_.empty() || strings_.empty() || blobs_.empty()) fail("missing required metadata stream");
}

void Metadata::tables() {
    Reader in{tables_,6};
    const auto heaps = in.byte();
    in.byte();
    const auto low = in.number(4);
    const Va valid = low | (Va{in.number(4)} << 32);
    if (valid >> layout_.size()) fail("unsupported metadata table");
    in.pos += 8; // Sorted
    for (unsigned t = 0; t < layout_.size(); ++t) if (valid & (Va{1} << t)) {
        layout_[t].rows = in.number(4);
        if (layout_[t].rows > 0xffffff) fail("metadata RID exceeds token width");
    }
    if (heaps & 0x40) in.number(4); // optional extra-data word
    if (count(0) != 1 || !count(2)) fail("missing module or types");
    if (count(3) || count(5) || count(7) || count(19) || count(22)) fail("unoptimized pointer tables unsupported");
    auto width = [&](Byte field) {
        if (field == Short) return 2u;
        if (field == Long) return 4u;
        if (field < Short) return count(field) < 65536 ? 2u : 4u;
        if (field <= Blob) return (heaps & (1u << (field-Text))) ? 4u : 2u;
        const auto& code = codes[field-TypeRef];
        for (auto target : code.tables) if (count(target) >= (65536u >> code.bits)) return 4u;
        return 2u;
    };
    for (unsigned t = 0; t < layout_.size(); ++t) {
        auto& table = layout_[t];
        table.offset = static_cast<Word>(in.pos);
        for (auto field : schema[t].fields) {
            if (!field) break;
            table.size += width(field);
            table.offsets[++table.columns] = static_cast<Byte>(table.size);
        }
        in.pos += std::size_t{table.size} * table.rows;
        if (in.pos > tables_.size()) fail("truncated metadata table " + std::to_string(t));
    }
    for (Word rid = 1; rid <= count(28); ++rid) {
        const auto token = coded(cell(28,rid,1),Forwarded);
        if (!imports_.emplace(token,rid).second) fail("duplicate ImplMap record");
    }
}

Word Metadata::count(unsigned table) const {
    if (table >= layout_.size()) fail("invalid table number");
    return layout_[table].rows;
}

Word Metadata::cell(unsigned table, Word rid, unsigned column) const {
    if (!rid || rid > count(table)) fail("metadata row outside table " + std::to_string(table));
    const auto& t = layout_[table];
    if (column >= t.columns) fail("invalid metadata column");
    Reader in{tables_,t.offset+(rid-1)*t.size+t.offsets[column]};
    return in.number(t.offsets[column+1]-t.offsets[column]);
}

std::string Metadata::string(Word offset) const {
    if (offset >= strings_.size()) fail("string index outside heap");
    return ascii_z(strings_.subspan(offset),0x10000);
}

Bytes Metadata::blob(Word offset) const {
    Reader in{blobs_,offset};
    const auto size = in.compressed();
    return range(blobs_,in.pos,size);
}

std::u16string Metadata::user_string(Token token) const {
    if ((token >> 24) != 0x70) fail("invalid ldstr token");
    Reader in{users_,token & 0xffffff};
    const auto size = in.compressed();
    if (!(size & 1)) fail("invalid #US string length");
    const auto bytes = range(users_,in.pos,size);
    std::u16string value(size/2,0);
    if (!value.empty()) std::memcpy(value.data(),bytes.data(),size-1);
    return value;
}

Type Metadata::type(Reader& in, unsigned depth) const {
    if (depth >= 32) fail("nested signature limit");
    auto kind = in.byte();
    while (kind == 0x1f || kind == 0x20 || kind == 0x45) {
        if (kind != 0x45) in.compressed();
        kind = in.byte();
    }
    if (kind == Class || kind == ValueType) return {kind,0,coded(in.compressed(),TypeRef)};
    if (kind == Vector || kind == Pointer || kind == ByRef) {
        const auto inner = type(in,depth+1);
        return {kind,inner.kind,inner.token};
    }
    if (kind == GenericInst) {
        const auto base = type(in,depth+1);
        const auto args = in.compressed();
        if (args > 256) fail("generic arity limit");
        for (Word i = 0; i < args; ++i) type(in,depth+1);
        return base;
    }
    if (kind == Var || kind == MethodVar) return {kind,0,in.compressed()};
    if ((kind >= Void && kind <= String) || kind == Object || kind == NativeInt || kind == NativeUInt)
        return {kind};
    fail("unsupported signature element 0x" + hex(kind,2));
}

Signature Metadata::signature(Word offset) const {
    Reader in{blob(offset)};
    Signature result;
    const auto flags = in.byte();
    if ((flags & 15) != 0) fail("unsupported method calling convention");
    result.instance = flags & 0x20;
    if (flags & 0x10) {
        result.arity = in.compressed();
        if (!result.arity || result.arity > 256) fail("invalid generic arity");
    }
    const auto n = in.compressed();
    if (n > 1024) fail("argument count limit");
    result.result = type(in);
    for (Word i = 0; i < n; ++i) result.args.push_back(type(in));
    if (in.pos != in.bytes.size()) fail("invalid method signature length");
    return result;
}

// II.22.29 and II.23.2.15. An instantiation may refer to enclosing
// generic parameters. Substitution occurs in the calling frame.
Token Metadata::method_spec(Token token, std::vector<Type>& arguments) const {
    if ((token >> 24) != 43) return token;
    const auto rid = token & 0xffffff;
    Reader in{blob(cell(43,rid,1))};
    if (in.byte() != 0x0a) fail("invalid MethodSpec signature");
    const auto n = in.compressed();
    if (!n || n > 256) fail("invalid MethodSpec arity");
    for (Word i = 0; i < n; ++i) arguments.push_back(type(in));
    if (in.pos != in.bytes.size()) fail("invalid MethodSpec length");
    return coded(cell(43,rid,0),MethodRef);
}

Type Metadata::type_spec(Token token) const {
    if ((token >> 24) != 27) fail("expected TypeSpec");
    Reader in{blob(cell(27,token & 0xffffff,0))};
    const auto t = type(in);
    if (in.pos != in.bytes.size()) fail("invalid TypeSpec length");
    return t;
}

std::string Metadata::type_name(Token token) const {
    const auto table = token >> 24, rid = token & 0xffffff;
    if (table != 1 && table != 2) fail("unsupported type token 0x" + hex(token));
    auto ns = string(cell(table,rid,2));
    return (ns.empty() ? ns : ns+".") + string(cell(table,rid,1));
}

Token Metadata::owner(Token member) const {
    const unsigned table = member >> 24, rid = member & 0xffffff;
    if (!rid || rid > count(table) || (table != 4 && table != 6)) fail("invalid field or method token");
    const unsigned column = table == 4 ? 4 : 5;
    Word first = 1, last = count(2)+1;
    while (first < last) {
        const auto middle = (first+last)/2;
        if (cell(2,middle,column) <= rid) first = middle+1;
        else last = middle;
    }
    if (first == 1) fail("orphaned class member");
    return 0x02000000 | (first-1);
}

Token Metadata::initializer(Token type) const {
    if ((type >> 24) != 2) fail("type initializer requires a TypeDef");
    const auto rid = type & 0xffffff;
    const auto start = cell(2,rid,5);
    const auto end = rid < count(2) ? cell(2,rid+1,5) : count(6)+1;
    if (!start || start > end || end > count(6)+1) fail("invalid TypeDef method range");
    Token found{};
    for (Word i = start; i < end; ++i) {
        if ((cell(6,i,2) & 0x1000) && string(cell(6,i,3)) == ".cctor") {
            if (found) fail("duplicate type initializer");
            found = 0x06000000 | i;
        }
    }
    return found;
}

// ECMA-335 II.22.18. FieldRVA is an image-relative data record, never
// an address supplied by CIL. Check the declared field size independently
// of the destination array length, including compiler-generated structs.
std::vector<Byte> Metadata::field_data(Token field, Word length) const {
    const auto rid = field & 0xffffff;
    if ((field >> 24) != 4 || (cell(4,rid,0) & 0x110) != 0x110) fail("expected static RVA field");
    Word rva{}, size{};
    for (Word i = 1; i <= count(29); ++i) if (cell(29,i,1) == rid) {
        if (rva) fail("duplicate FieldRVA");
        rva = cell(29,i,0);
    }
    Reader in{blob(cell(4,rid,2))};
    if (in.byte() != 6) fail("invalid field data signature");
    const auto declared = type(in);
    switch (declared.kind) {
    case Boolean: case I1: case U1: size = 1; break;
    case Char: case I2: case U2: size = 2; break;
    case I4: case U4: case R4: size = 4; break;
    case I8: case U8: case R8: size = 8; break;
    case ValueType:
        if ((declared.token >> 24) != 2) fail("external FieldRVA value type");
        for (Word i = 1; i <= count(15); ++i)
            if (cell(15,i,2) == (declared.token & 0xffffff)) size = cell(15,i,1);
        break;
    default: fail("unsupported FieldRVA type");
    }
    if (!rva || !size || length > size || rva > size_ || size > size_-rva)
        fail("invalid FieldRVA size or location");
    return load(rva,length);
}

Method Metadata::describe(Token token) const {
    const auto table = token >> 24, rid = token & 0xffffff;
    Method m;
    m.token = token;
    if (table == 10) {
        m.owner = coded(cell(10,rid,0),Parent);
        m.name = string(cell(10,rid,1));
        m.signature = signature(cell(10,rid,2));
    } else if (table == 6) {
        m.owner = owner(token);
        m.name = string(cell(6,rid,3));
        m.signature = signature(cell(6,rid,4));
        const auto flags = cell(6,rid,2), rva = cell(6,rid,0);
        if (m.signature.instance == !!(flags & 0x10)) fail("inconsistent static method signature");
        if (flags & 0x2000) {
            const auto row = imports_.find(token);
            if (rva || row == imports_.end() || m.signature.instance) fail("invalid P/Invoke mapping");
            m.dll = string(cell(26,cell(28,row->second,3),0));
            m.symbol = string(cell(28,row->second,2));
            if (m.dll.empty() || m.symbol.empty()) fail("empty P/Invoke name");
        } else {
            if (!rva || (cell(6,rid,1) & 7)) fail("expected a managed IL method body");
            body(m,rva);
        }
    } else fail("unsupported method token 0x" + hex(token));
    m.type = type_name(m.owner);
    return m;
}

const Method& Metadata::method(Token token) {
    if (const auto it = methods_.find(token); it != methods_.end()) return it->second;
    try {
        return methods_.emplace(token,describe(token)).first->second;
    } catch (const Error& e) {
        fail("method 0x" + hex(token) + " IL_0000: " + e.what());
    }
}

void Metadata::body(Method& m, Word rva) const {
    const auto first = load(rva,1).front();
    Word header{}, size{};
    if ((first & 3) == 2) {
        m.max_stack = 8;
        header = 1;
        size = first >> 2;
    } else if ((first & 3) == 3) {
        const auto bytes = load(rva,12);
        Reader in{bytes};
        const auto flags = in.number(2);
        header = (flags >> 12)*4;
        if ((rva & 3) || header < 12) fail("invalid fat method header");
        if (flags & 8) fail("CIL exception sections unsupported");
        m.max_stack = in.number(2);
        size = in.number(4);
        const auto local = in.number(4);
        if (local) {
            if ((local >> 24) != 17) fail("invalid local signature token");
            Reader locals{blob(cell(17,local & 0xffffff,0))};
            if (locals.byte() != 7) fail("invalid local signature");
            const auto n = locals.compressed();
            if (n > 65535) fail("local count limit");
            for (Word i = 0; i < n; ++i) m.locals.push_back(type(locals));
            if (locals.pos != locals.bytes.size()) fail("invalid local signature length");
        }
    } else fail("invalid method header");
    if (!size || size > max_body || header > size_-rva) fail("invalid method body size");
    m.code = load(rva+header,size);
}

} // namespace transmute::win64::managed::detail
