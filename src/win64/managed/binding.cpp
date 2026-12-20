#include "win64/managed/binding.hpp"

#include <algorithm>
#include <cctype>

namespace transmute::win64::managed::detail {
namespace {

struct Identity {
    std::string name, culture;
    std::array<Word,4> version;
    bool signed_key;
    bool operator==(const Identity&) const = default;
};

Identity identity(const Metadata& image, Word ref) {
    // The Assembly table has a leading HashAlgId column. AssemblyRef
    // starts with MajorVersion and ends with an optional hash blob.
    const auto table = ref ? 35u : 32u;
    if (!ref && image.count(table) != 1) fail("missing or duplicate Assembly row");
    auto cell = [&](unsigned column) { return image.cell(table,ref ? ref : 1,column + !ref); };
    Identity id{image.string(cell(6)),image.string(cell(7)),{cell(0),cell(1),cell(2),cell(3)},
                !image.blob(cell(5)).empty() || (cell(4)&1)};
    if (id.name.empty() || id.name.size() > 1024 || id.name.back() == '.' || id.name.back() == ' ' ||
        id.name.find_first_of("\\/:*?\"<>|") != std::string::npos ||
        std::ranges::any_of(id.name,[](unsigned char c) { return c < 32; }))
        fail("invalid managed assembly name");
    std::ranges::transform(id.name,id.name.begin(),[](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return id;
}

} // namespace

const Metadata* Assemblies::assembly(const Metadata& source, Token reference) {
    // Core type references are served by the bounded CLI intrinsics. No
    // framework assembly or local installation is searched for them.
    for (unsigned depth = 0; source.enclosing(reference); ++depth) {
        if (depth >= 32) fail("nested TypeRef limit");
        reference = source.enclosing(reference);
    }
    const auto scope = source.cell(1,reference & 0xffffff,0);
    if ((scope&3) != 2 || !(scope>>2)) fail("unsupported managed TypeRef scope");
    const auto expected = identity(source,scope>>2);
    const auto& key = expected.name;
    if (key == "mscorlib" || key == "system.private.corelib" || key == "system.runtime" ||
        key == "system.console" || key == "netstandard" ||
        ((key == "system.core" || key == "system.linq") &&
         source.type_name(reference) == "System.Linq.Enumerable")) return nullptr;
    if (expected.signed_key) fail("signed managed assembly binding unsupported");
    const auto simple = source.string(source.cell(35,scope>>2,6));
    const Metadata* target{};
    if (program_.count(32) && identity(program_,0).name == key) target = &program_;
    else if (const auto it = loaded_.find(key); it != loaded_.end()) target = it->second.get();
    else {
        if (loaded_.size() >= 128) fail("managed assembly count limit");
        progress_();
        const auto image = host_.assembly ? host_.assembly(simple) : std::nullopt;
        if (!image) fail("missing managed assembly " + simple);
        auto library = std::make_unique<Metadata>(memory_,image->base,image->size,image->cli,true);
        metadata_bytes_ += library->data_.size();
        if (metadata_bytes_ > (64u<<20)) fail("managed assembly metadata limit");
        target = library.get();
        loaded_.emplace(key,std::move(library));
    }
    if (identity(*target,0) != expected) fail("managed assembly identity mismatch for " + simple);
    return target;
}

Type Assemblies::definition(Type type) {
    if ((type.token >> 24) != 1 || !type.image) return type;
    const Key key{type.image,type.token};
    if (!types_.contains(key)) {
        const auto& source = *type.image;
        auto raw = type;
        if (const auto* target = assembly(source,type.token)) {
            const auto name = source.type_name(type.token);
            Token found{};
            for (Word i = 1; i <= target->count(2); ++i) {
                if (!target->exported(0x02000000|i) || target->type_name(0x02000000|i) != name) continue;
                if (found) fail("ambiguous public managed type " + name);
                found = 0x02000000|i;
            }
            if (!found) fail("unresolved public managed type " + name);
            raw.image = target;
            raw.token = found;
        }
        types_.emplace(key,raw);
    }
    const auto& resolved = types_.at(key);
    type.token = resolved.token;
    type.image = resolved.image;
    return type;
}

bool Assemblies::same(Type a, Type b) {
    if (a == b) return true;
    if (a.kind != b.kind || a.element != b.element) return false;
    a = definition(a);
    b = definition(b);
    if (a == b) return true;
    // The same intrinsic may have different TypeRef row numbers in two
    // modules. Never compare a TypeDef using only its name or row number.
    return (a.token >> 24) == 1 && (b.token >> 24) == 1 && a.image && b.image &&
           a.image->type_name(a.token) == b.image->type_name(b.token);
}

bool Assemblies::assignable(Type actual, Type expected) {
    actual = definition(actual);
    expected = definition(expected);
    if (same(actual,expected)) return true;
    if (!actual.image || !expected.image) return false;
    if (actual.image == expected.image && actual.image->assignable(actual.token,expected.token)) return true;
    for (unsigned depth = 0; (actual.token >> 24) == 2 && depth < 128; ++depth) {
        const auto parent = actual.image->base(actual.token);
        if (!parent) return false;
        actual = definition({Class,0,parent,actual.image});
        if (same(actual,expected)) return true;
    }
    return false;
}

// Compare the full serialized shape, including all generic arguments.
// Numeric TypeDefOrRef tokens cannot be compared across images. Even
// byte-identical blobs can name two unrelated classes with equal RIDs.
bool Assemblies::equivalent(const Metadata& source, const Metadata& target,
                            Reader& a, Reader& b, unsigned depth) {
    if (depth >= 32) fail("nested member signature limit");
    const auto kind = a.byte();
    if (kind != b.byte()) return false;
    switch (kind) {
    case Class: case ValueType:
        --a.pos;
        --b.pos;
        return same(source.type(a),target.type(b));
    case ByRef: case Vector: case Pointer: case 0x45:
        return equivalent(source,target,a,b,depth+1);
    case GenericInst: {
        if (!equivalent(source,target,a,b,depth+1)) return false;
        const auto count = a.compressed();
        if (count > 256 || count != b.compressed()) return false;
        for (Word i = 0; i < count; ++i)
            if (!equivalent(source,target,a,b,depth+1)) return false;
        return true;
    }
    case Var: case MethodVar: return a.compressed() == b.compressed();
    default:
        if ((kind >= Void && kind <= String) || kind == NativeInt || kind == NativeUInt || kind == Object)
            return true;
        fail("unsupported managed member signature element 0x" + hex(kind,2));
    }
}

bool Assemblies::signatures(const Metadata& source, const Metadata& target,
                            Bytes left, Bytes right, bool field) {
    Reader a{left}, b{right};
    const auto flags = a.byte();
    if (flags != b.byte()) return false;
    if (field && flags != 6) fail("invalid referenced field signature");
    if (!field && (flags&16) && a.compressed() != b.compressed()) return false;
    const auto args = field ? 0u : a.compressed();
    if (args > 1024 || (!field && args != b.compressed())) return false;
    for (Word i = 0; i <= args; ++i)
        if (!equivalent(source,target,a,b,0)) return false;
    return a.pos == left.size() && b.pos == right.size();
}

Assemblies::Key Assemblies::member(const Metadata& source, Token token, bool field) {
    const Key key{&source,token};
    if ((token >> 24) != 10) return key;
    if (const auto it = members_.find(key); it != members_.end()) return it->second;
    const auto rid = token & 0xffffff;
    const auto owner = definition({Class,0,source.member_parent(token),&source});
    if (owner.image == &source) return members_.emplace(key,key).first->second;
    const auto& target = *owner.image;
    const auto [start,end] = target.members(owner.token,field);
    const auto name = source.string(source.cell(10,rid,1));
    const auto signature = source.blob(source.cell(10,rid,2));
    const auto table = field ? 4u : 6u;
    Token found{};
    for (Word i = start; i < end; ++i) {
        if ((target.cell(table,i,field ? 0 : 2)&7) != 6 ||
            target.string(target.cell(table,i,field ? 1 : 3)) != name) continue;
        const auto candidate = target.blob(target.cell(table,i,field ? 2 : 4));
        if (!signatures(source,target,signature,candidate,field)) continue;
        if (found) fail("ambiguous managed member " + name);
        found = (table<<24)|i;
    }
    if (!found) fail("unresolved public managed member " + target.type_name(owner.token) + "::" + name);
    return members_.emplace(key,Key{&target,found}).first->second;
}

const Method& Assemblies::method(const Metadata& source, Token token) {
    const auto& original = source.method(token);
    const auto [image,definition] = member(source,token,false);
    return image == &source ? original : image->method(definition);
}

std::pair<const Metadata*,Token> Assemblies::field(const Metadata& source, Token token) {
    return member(source,token,true);
}

} // namespace transmute::win64::managed::detail
