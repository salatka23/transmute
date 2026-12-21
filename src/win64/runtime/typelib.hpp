#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

// In-memory model of an OLE Automation type library. The fields follow the
// public TYPEATTR, FUNCDESC, VARDESC and TLIBATTR descriptions ([MS-OAUT]
// 2.2.42-2.2.45). read_msft and write_msft convert between this model and the
// MSFT file layout; everything else (ITypeLib, ITypeInfo, ICreateTypeInfo)
// works on the model only.
namespace transmute::win64::typelib {

using Guid = std::array<std::uint8_t,16>;
using Text = std::u16string;

// A constant, default value or custom datum. Text carries BSTR values.
struct Variant {
    std::uint16_t vt{};
    std::uint64_t bits{};
    Text text;
    bool operator==(const Variant&) const = default;
};
using CustomData = std::vector<std::pair<Guid,Variant>>;

// TYPEDESC. PTR and SAFEARRAY point at inner; CARRAY uses inner as the
// element and bounds as (cElements, lLbound) pairs; USERDEFINED names href.
struct Type {
    std::uint16_t vt{};
    std::shared_ptr<Type> inner;
    std::uint32_t href{};
    std::vector<std::pair<std::uint32_t,std::int32_t>> bounds;
    bool operator==(const Type& other) const {
        if (vt!=other.vt || href!=other.href || bounds!=other.bounds) return false;
        if (!inner || !other.inner) return !inner && !other.inner;
        return *inner==*other.inner;
    }
};

struct Param {
    Text name;
    bool named{};
    Type type;
    std::uint16_t flags{};
    std::optional<Variant> fallback; // PARAMDESCEX default value
    CustomData custom;
};

struct Func {
    std::int32_t memid{};
    std::uint32_t funckind{1}, invkind{1}, callconv{4};
    std::int16_t vft{};
    std::uint16_t flags{};
    Type result;
    std::vector<Param> params;
    std::int16_t optional{};
    Text name, doc;
    std::uint32_t help{}, help_string_context{};
    bool has_entry{};
    bool entry_ordinal{};
    std::uint16_t ordinal{};
    Text entry;
    CustomData custom;
};

struct Var {
    std::int32_t memid{};
    Text name, doc;
    Type type;
    std::uint16_t flags{};
    std::uint32_t kind{}; // VARKIND
    std::uint32_t offset{};
    Variant value;
    std::uint32_t help{}, help_string_context{};
    CustomData custom;
};

struct Impl {
    std::uint32_t href{};
    std::int32_t flags{};
    CustomData custom;
};

struct Info {
    std::uint32_t kind{}; // TYPEKIND
    bool has_guid{};
    Guid guid{};
    Text name, doc, schema, dll;
    std::uint32_t help{}, help_string_context{};
    std::uint16_t flags{}, major{}, minor{}, align{4};
    std::uint32_t size{};
    std::uint16_t vft{}; // bytes, for 8-byte pointers
    Type alias;
    std::vector<Func> funcs;
    std::vector<Var> vars;
    std::vector<Impl> impls;
    CustomData custom;
};

struct Import {
    Guid lib{};
    std::uint16_t major{}, minor{};
    std::uint32_t lcid{};
    Text file;
    bool by_guid{true};
    Guid type{};
    std::uint32_t index{};
    std::uint32_t kind{3};
};

struct Library {
    Guid guid{};
    std::uint32_t lcid{}, syskind{3};
    std::uint16_t major{}, minor{}, flags{};
    Text name, doc, helpfile, helpdll;
    bool has_name{}, has_doc{}, has_helpfile{};
    std::uint32_t help{}, help_string_context{};
    std::vector<std::shared_ptr<Info>> infos;
    std::vector<Import> imports;
    CustomData custom;
    std::uint32_t dispatch{0xffffffff}; // HREFTYPE of IDispatch, if any
    Text path;
};

// Local HREFTYPEs are typeinfo indices times 100. Imported ones are the
// import index times 12, plus one.
constexpr std::uint32_t local_href(std::size_t index) { return std::uint32_t(index*100); }
constexpr bool imported(std::uint32_t href) { return href!=0xffffffff && (href&1); }
constexpr std::size_t import_index(std::uint32_t href) { return href/12; }
constexpr std::uint32_t import_href(std::size_t index) { return std::uint32_t(index*12+1); }

struct FormatError {};
std::shared_ptr<Library> read_msft(std::span<const std::uint8_t> data);
std::vector<std::uint8_t> write_msft(const Library& library);

} // namespace transmute::win64::typelib
