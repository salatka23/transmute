#include "win64/media/ds.hpp"

// IDispatch of the interfaces that scripts can use, as far as it tells which
// interface this is.
namespace transmute::win64::media::ds {
namespace {

extern const Interface type_info_type;

struct TypeInfo : Object {
    Guid id;
    Dword methods{};
    std::vector<const Interface*> interfaces() const override { return {&type_info_type}; }

    Va GetTypeAttr(Context& x) {
        if (!x.arg(1)) return e_invalid_arg;
        constexpr Dword dispatch = 4; // TKIND_DISPATCH
        const auto p = x.task_alloc(96);
        x.memory.write(p, std::array<Byte, 96>{});
        x.memory.write(p, id);
        x.memory.write(p + 24, std::array<Dword, 2>{~0u, ~0u}); // no constructor or destructor
        x.memory.write(p + 40, std::array<Dword, 2>{8, dispatch});
        x.memory.write(p + 48, std::array<std::uint16_t, 6>{std::uint16_t(methods), 0, 1, std::uint16_t(8 * 7), 8, 0x1050}); // dual, oleautomation, dispatchable
        x.memory.write(p + 60, std::array<std::uint16_t, 2>{1, 0});
        x.put(1, p);
        return s_ok;
    }
    Va ReleaseTypeAttr(Context& x) {
        if (x.arg(1)) x.task_free(x.arg(1));
        return s_ok;
    }
};
constexpr Method type_info_methods[] = {
    MEDIA_METHOD(TypeInfo, GetTypeAttr), MEDIA_MISSING(GetTypeComp), MEDIA_MISSING(GetFuncDesc), MEDIA_MISSING(GetVarDesc), MEDIA_MISSING(GetNames),
    MEDIA_MISSING(GetRefTypeOfImplType), MEDIA_MISSING(GetImplTypeFlags), MEDIA_MISSING(GetIDsOfNames), MEDIA_MISSING(Invoke), MEDIA_MISSING(GetDocumentation),
    MEDIA_MISSING(GetDllEntry), MEDIA_MISSING(GetRefTypeInfo), MEDIA_MISSING(AddressOfMember), MEDIA_MISSING(CreateInstance), MEDIA_MISSING(GetMops),
    MEDIA_MISSING(GetContainingTypeLib), MEDIA_METHOD(TypeInfo, ReleaseTypeAttr), MEDIA_MISSING(ReleaseFuncDesc), MEDIA_MISSING(ReleaseVarDesc)};
constexpr Interface type_info_type{"DirectShowTypeInfo", guid(0x00020401, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}), nullptr, type_info_methods};

Va GetTypeInfoCount(Object&, Context& x) { return x.put(1, 1u) ? s_ok : e_pointer; }

Va GetTypeInfo(Object& object, Context& x) {
    if (!x.arg(3)) return e_pointer;
    x.put(3, Va{});
    if (x.u32(1)) return 0x8002000bu; // DISP_E_BADINDEX
    unsigned face{};
    x.core.find(x.arg(0), &face);
    const auto* type = object.interfaces().at(face - 1);
    while (type->base != &dispatch_type) type = type->base;
    const auto info = x.core.make<TypeInfo>();
    info->id = type->id;
    info->methods = Dword(type->methods.size());
    return x.give(x.arg(3), info, type_info_type);
}

constexpr Method dispatch_methods[] = {{"GetTypeInfoCount", GetTypeInfoCount}, {"GetTypeInfo", GetTypeInfo}, MEDIA_MISSING(GetIDsOfNames), MEDIA_MISSING(Invoke)};

} // namespace

constexpr Interface dispatch_type{"DirectShowDispatch", null_guid, nullptr, dispatch_methods};

} // namespace transmute::win64::media::ds
