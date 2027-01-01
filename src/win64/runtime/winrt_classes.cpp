// Windows Runtime activation and the runtime classes that desktop toolkits
// use, from the Microsoft Learn UWP reference and the public interface
// definitions of Windows.UI.ViewManagement.
//
// Every object is agile and answers IUnknown, IInspectable and the
// interfaces of its class. The desktop's settings do not change while a
// program runs, so change handlers are kept until they are removed and
// never called.
#include "win64/runtime/service_util.hpp"

#include <array>
#include <bit>
#include <map>
#include <span>

namespace transmute::win64 {
namespace {

using Dword = std::uint32_t;
using Context = CoreOps::Context;
using Guid = std::array<std::uint8_t,16>;
constexpr std::string_view B = "combase.dll", O = "ole32.dll", U = "user32.dll", L = "winrt.object";
constexpr Va e_invalidarg = 0x80070057, e_pointer = 0x80004003, e_nointerface = 0x80004002, e_outofmemory = 0x8007000e,
    class_not_registered = 0x80040154;

consteval std::uint8_t nibble(char c) {
    return std::uint8_t(c <= '9' ? c-'0' : (c | 32)-'a'+10);
}
// Registry form to memory form: the first three fields are little-endian.
consteval Guid guid(const char (&text)[37]) {
    std::array<std::uint8_t,16> bytes{};
    for (unsigned i = 0, n = 0; i < 36;) {
        if (text[i] == '-') { ++i; continue; }
        bytes[n++] = std::uint8_t(nibble(text[i]) << 4 | nibble(text[i+1]));
        i += 2;
    }
    return {bytes[3],bytes[2],bytes[1],bytes[0],bytes[5],bytes[4],bytes[7],bytes[6],
            bytes[8],bytes[9],bytes[10],bytes[11],bytes[12],bytes[13],bytes[14],bytes[15]};
}
constexpr Guid iid_unknown = guid("00000000-0000-0000-c000-000000000046"),
    iid_inspectable = guid("af86e2e0-b12d-4c6a-9c5a-d7aa65101e90"),
    iid_agile = guid("94ea2b94-e9cc-49e0-c0ff-ee64ca8f5b90"),
    iid_factory = guid("00000035-0000-0000-c000-000000000046"),
    iid_weak = guid("00000037-0000-0000-c000-000000000046"),
    iid_weak_source = guid("00000038-0000-0000-c000-000000000046");

struct Interface {
    Guid iid;
    std::span<const std::string_view> methods; // after those of the base interface
    bool plain{};                          // the base is IUnknown, not IInspectable
};
struct Class {
    std::u16string_view name;
    std::span<const Interface> instance;
};

constexpr std::string_view settings_methods[]{
    "HandPreference","CursorSize","ScrollBarSize","ScrollBarArrowSize","ScrollBarThumbBoxSize",
    "MessageDuration","AnimationsEnabled","CaretBrowsingEnabled","CaretBlinkRate","CaretWidth",
    "DoubleClickTime","MouseHoverTime","UIElementColor"};
constexpr std::string_view scale_methods[]{"TextScaleFactor","AddHandler","RemoveHandler"};
constexpr std::string_view color_methods[]{"GetColorValue","AddHandler","RemoveHandler"};
constexpr std::string_view effects_methods[]{"AdvancedEffectsEnabled","AddHandler","RemoveHandler"};
constexpr std::string_view access_methods[]{"HighContrast","HighContrastScheme","AddHandler","RemoveHandler"};
constexpr std::string_view source_methods[]{"GetWeakReference"}, factory_methods[]{"ActivateInstance"}, weak_methods[]{"Resolve"};
constexpr Interface settings[]{
    {guid("85361600-1c63-4627-bcb1-3a89e0bc9c55"),settings_methods},
    {guid("bad82401-2721-44f9-bb91-2bb228be442f"),scale_methods},
    {guid("03021be4-5254-4781-8194-5168f7d06d7b"),color_methods},
    {guid("52bb3002-919b-4d6b-9b78-8dd66ff4b93b"),effects_methods},
    {iid_weak_source,source_methods,true},
};
constexpr Interface accessibility[]{
    {guid("fe0e8147-c4c0-4562-b962-1327b52ad5b9"),access_methods},
    {iid_weak_source,source_methods,true},
};
constexpr Interface factory_interfaces[]{{iid_factory,factory_methods}}, weak_interfaces[]{{iid_weak,weak_methods,true}};
constexpr Class classes[]{
    {u"Windows.UI.ViewManagement.UISettings",settings},
    {u"Windows.UI.ViewManagement.AccessibilitySettings",accessibility},
};

enum class Role { Instance, Factory, Weak };
struct Object {
    Va base{};
    Dword refs = 1;
    const Class* type{};
    Role role{};
    std::weak_ptr<Object> target; // of a weak reference
    std::span<const Interface> interfaces;
    std::map<Va,Va> handlers; // token -> delegate
};
struct Objects {
    std::mutex mutex;
    std::map<Va,std::shared_ptr<Object>> live; // by start of the interface array
    std::map<Guid,Va> vtables;
    std::map<const Class*,std::shared_ptr<Object>> factories; // one each, never freed
    Va next_token = 1;
};
Objects& objects(std::mutex& guard, std::map<std::string,std::shared_ptr<void>,std::less<>>& states) {
    std::lock_guard lock(guard);
    auto& slot = states["winrt"];
    if (!slot) slot = std::make_shared<Objects>();
    return *std::static_pointer_cast<Objects>(slot);
}

std::u16string hstring(Context& x, Va handle) {
    if (!handle) return {};
    const auto scratch = CoreOps::scratch(x,16);
    const auto data = CoreOps::invoke(x,B,"WindowsGetStringRawBuffer",{handle,scratch.address});
    std::u16string text(x.m.read<Dword>(scratch.address),u'\0');
    x.m.read(data,text.data(),text.size()*2);
    return text;
}
Va make_hstring(Context& x, std::u16string_view text, Va output) {
    const auto bytes = service::encoded(text,true);
    const auto scratch = CoreOps::scratch(x,bytes.size());
    x.m.write(scratch.address,bytes.data(),bytes.size());
    return CoreOps::invoke(x,B,"WindowsCreateString",{scratch.address,text.size(),output});
}
int metric(Context& x, unsigned index) { return int(CoreOps::invoke(x,U,"GetSystemMetrics",{index})); }

} // namespace

std::span<const CoreOps::Entry> CoreOps::winrt() {
    static constexpr auto state = [](Context& x) -> Objects& { return objects(x.r.core_mutex_,x.r.core_state_); };
    static constexpr auto self = [](Context& x) -> std::shared_ptr<Object> {
        auto& s = state(x);
        std::lock_guard lock(s.mutex);
        const auto address = x.arg(0);
        auto it = s.live.upper_bound(address);
        if (it == s.live.begin()) return nullptr;
        const auto& object = (--it)->second;
        const auto offset = address-object->base;
        return offset%8 || offset/8 >= object->interfaces.size() ? nullptr : object;
    };
    static constexpr auto vtable = [](Context& x, const Interface& type) -> Va {
        auto& s = state(x);
        {
            std::lock_guard lock(s.mutex);
            if (const auto it = s.vtables.find(type.iid); it != s.vtables.end()) return it->second;
        }
        std::vector<Va> slots;
        slots.reserve((type.plain ? 3 : 6)+type.methods.size());
        for (std::string_view method : {"QueryInterface","AddRef","Release"}) slots.push_back(x.r.register_service(L,method,false));
        if (!type.plain)
            for (std::string_view method : {"GetIids","GetRuntimeClassName","GetTrustLevel"})
                slots.push_back(x.r.register_service(L,method,false));
        for (auto method : type.methods) slots.push_back(x.r.register_service(L,method,false));
        const auto table = x.r.vm_.allocate(8*slots.size(),true);
        if (!table) return 0;
        x.m.write(table,slots.data(),8*slots.size());
        Va published;
        {
            std::lock_guard lock(s.mutex);
            published = s.vtables.emplace(type.iid,table).first->second;
        }
        if (published != table) x.r.vm_.release(table);
        return published;
    };
    static constexpr auto create = [](Context& x, const Class& type, Role role) -> std::shared_ptr<Object> {
        auto object = std::make_shared<Object>();
        object->type = &type;
        object->role = role;
        object->interfaces = type.instance;
        if (role == Role::Factory) object->interfaces = factory_interfaces;
        if (role == Role::Weak) object->interfaces = weak_interfaces;
        object->base = x.r.vm_.allocate(8*object->interfaces.size(),true);
        if (!object->base) return nullptr;
        for (std::size_t i = 0; i < object->interfaces.size(); ++i) {
            const auto table = vtable(x,object->interfaces[i]);
            if (!table) { x.r.vm_.release(object->base); return nullptr; }
            x.m.write<Va>(object->base+8*i,table);
        }
        auto& s = state(x);
        std::lock_guard lock(s.mutex);
        s.live.emplace(object->base,object);
        return object;
    };
    static constexpr auto query = [](Context& x, Object& object, Va iid, Va output) -> Va {
        if (!output) return e_pointer;
        x.m.write<Va>(output,0);
        if (!iid) return e_invalidarg;
        const auto wanted = x.m.read<Guid>(iid);
        for (std::size_t i = 0; i < object.interfaces.size(); ++i) {
            const bool primary = !i && (wanted == iid_unknown || (wanted == iid_inspectable && object.role != Role::Weak) ||
                                        (wanted == iid_agile && object.role == Role::Instance));
            if (!primary && object.interfaces[i].iid != wanted) continue;
            x.m.write<Va>(output,object.base+8*i);
            auto& s = state(x);
            std::lock_guard lock(s.mutex);
            ++object.refs;
            return 0;
        }
        return e_nointerface;
    };
    static constexpr auto drop = [](Context& x, const std::shared_ptr<Object>& object) -> Va {
        auto& s = state(x);
        std::map<Va,Va> handlers;
        {
            std::lock_guard lock(s.mutex);
            if (--object->refs) return object->refs;
            s.live.erase(object->base);
            handlers.swap(object->handlers);
        }
        for (const auto [token,delegate] : handlers) x.c.callback(x.m.read<Va>(x.m.read<Va>(delegate)+16),std::array<Va,1>{delegate});
        x.r.vm_.release(object->base);
        return 0;
    };
    // The class factory for an activatable class, or an HRESULT.
    static constexpr auto activate = [](Context& x, Va output, bool factory) -> Va {
        if (!output) return e_pointer;
        x.m.write<Va>(output,0);
        const auto name = hstring(x,x.arg(0));
        if (name.empty()) return e_invalidarg;
        const auto scratch = CoreOps::scratch(x,16);
        if (const auto status = Dword(invoke(x,O,"CoGetApartmentType",{scratch.address,scratch.address+4}))) return status;
        for (const auto& type : classes) {
            if (type.name != name) continue;
            if (!factory) {
                const auto object = create(x,type,Role::Instance);
                if (!object) return e_outofmemory;
                x.m.write<Va>(output,object->base);
                return 0;
            }
            auto& s = state(x);
            std::shared_ptr<Object> shared;
            {
                std::lock_guard lock(s.mutex);
                if (const auto it = s.factories.find(&type); it != s.factories.end()) shared = it->second;
            }
            if (!shared) {
                const auto created = create(x,type,Role::Factory);
                if (!created) return e_outofmemory;
                {
                    std::lock_guard lock(s.mutex);
                    shared = s.factories.emplace(&type,created).first->second;
                }
                if (shared != created) drop(x,created);
            }
            return query(x,*shared,x.arg(1),output);
        }
        return class_not_registered;
    };
    static constexpr auto put = [](Context& x, auto value) -> Va {
        if (!x.arg(1)) return e_pointer;
        x.m.write(x.arg(1),value);
        return 0;
    };
    static constexpr auto size = [](Context& x, int width, int height) -> Va {
        return put(x,std::array<float,2>{float(width),float(height)});
    };
    static constexpr auto parameter = [](Context& x, unsigned action) -> Dword {
        const auto value = CoreOps::scratch(x,16);
        invoke(x,U,"SystemParametersInfoW",{action,0,value.address,0});
        return x.m.read<Dword>(value.address);
    };
    // The user's accent palette, from lightest to darkest, as red, green,
    // blue and unused bytes. Windows writes the default one when it is absent.
    static constexpr auto palette = [](Context& x) -> std::array<Dword,8> {
        constexpr Va current_user = 0xffffffff80000001, binary_only = 8, set_value = 2;
        constexpr std::string_view R = "advapi32.dll";
        const auto space = CoreOps::scratch(x,512);
        const auto at = space.address, key_name = at+64, value_name = at+256;
        const auto key = service::encoded(u"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Accent",true);
        const auto value = service::encoded(u"AccentPalette",true);
        x.m.write(key_name,key.data(),key.size());
        x.m.write(value_name,value.data(),value.size());
        x.m.write<Dword>(at+32,32);
        std::array<Dword,8> colors{0xffd8a6,0xedb976,0xe39c42,0xd77800,0x9e5a00,0x754200,0x422600,0x981788};
        if (!Dword(invoke(x,R,"RegGetValueW",{current_user,key_name,value_name,binary_only,0,at,at+32})) &&
            x.m.read<Dword>(at+32) == 32) return x.m.read<std::array<Dword,8>>(at);
        x.m.write(at,colors);
        if (!Dword(invoke(x,R,"RegCreateKeyExW",{current_user,key_name,0,0,0,set_value,0,at+40,0}))) {
            const auto handle = x.m.read<Va>(at+40);
            invoke(x,R,"RegSetValueExW",{handle,value_name,0,3,at,32});
            invoke(x,R,"RegCloseKey",{handle});
        }
        return colors;
    };
    static constexpr auto high_contrast = [](Context& x) -> bool {
        const auto space = CoreOps::scratch(x,16);
        x.m.write<Dword>(space.address,16); // HIGHCONTRASTW: size, flags, scheme name
        return invoke(x,U,"SystemParametersInfoW",{0x42,16,space.address,0}) && (x.m.read<Dword>(space.address+4) & 1);
    };
    // Windows.UI.Color: alpha, red, green, blue bytes.
    static constexpr auto color = [](Dword rgb) {
        return std::array<std::uint8_t,4>{0xff,std::uint8_t(rgb >> 16),std::uint8_t(rgb >> 8),std::uint8_t(rgb)};
    };

    static constexpr Entry entries[]{
        {B,"RoGetActivationFactory",[](Context& x) -> Va { return activate(x,x.arg(2),true); }},
        {B,"RoActivateInstance",[](Context& x) -> Va { return activate(x,x.arg(1),false); }},

        {L,"QueryInterface",[](Context& x) -> Va {
            const auto object = self(x);
            return object ? query(x,*object,x.arg(1),x.arg(2)) : e_invalidarg;
        }},
        {L,"AddRef",[](Context& x) -> Va {
            const auto object = self(x);
            if (!object) return 0;
            auto& s = state(x);
            std::lock_guard lock(s.mutex);
            return ++object->refs;
        }},
        {L,"Release",[](Context& x) -> Va {
            const auto object = self(x);
            return object ? drop(x,object) : 0;
        }},
        {L,"GetIids",[](Context& x) -> Va {
            const auto object = self(x);
            if (!object || !x.arg(1) || !x.arg(2)) return e_pointer;
            const auto list = invoke(x,O,"CoTaskMemAlloc",{16*object->interfaces.size()});
            if (!list) return e_outofmemory;
            for (std::size_t i = 0; i < object->interfaces.size(); ++i) x.m.write(list+16*i,object->interfaces[i].iid);
            x.m.write<Dword>(x.arg(1),Dword(object->interfaces.size()));
            x.m.write<Va>(x.arg(2),list);
            return 0;
        }},
        {L,"GetRuntimeClassName",[](Context& x) -> Va {
            const auto object = self(x);
            return object && x.arg(1) ? make_hstring(x,object->type->name,x.arg(1)) : e_pointer;
        }},
        {L,"GetTrustLevel",[](Context& x) -> Va { return put(x,Dword(0)); }}, // BaseTrust
        {L,"ActivateInstance",[](Context& x) -> Va {
            const auto factory = self(x);
            if (!factory || !x.arg(1)) return e_pointer;
            x.m.write<Va>(x.arg(1),0);
            const auto object = create(x,*factory->type,Role::Instance);
            if (!object) return e_outofmemory;
            x.m.write<Va>(x.arg(1),object->base);
            return 0;
        }},
        {L,"AddHandler",[](Context& x) -> Va {
            // (this, delegate, EventRegistrationToken*)
            const auto object = self(x);
            const auto delegate = x.arg(1);
            if (!object || !delegate || !x.arg(2)) return e_pointer;
            x.c.callback(x.m.read<Va>(x.m.read<Va>(delegate)+8),std::array<Va,1>{delegate});
            auto& s = state(x);
            std::lock_guard lock(s.mutex);
            const auto token = s.next_token++;
            object->handlers.emplace(token,delegate);
            x.m.write<Va>(x.arg(2),token);
            return 0;
        }},
        {L,"RemoveHandler",[](Context& x) -> Va {
            const auto object = self(x);
            if (!object) return e_pointer;
            Va delegate = 0;
            {
                auto& s = state(x);
                std::lock_guard lock(s.mutex);
                const auto it = object->handlers.find(x.arg(1));
                if (it == object->handlers.end()) return 0;
                delegate = it->second;
                object->handlers.erase(it);
            }
            x.c.callback(x.m.read<Va>(x.m.read<Va>(delegate)+16),std::array<Va,1>{delegate});
            return 0;
        }},

        {L,"GetWeakReference",[](Context& x) -> Va {
            const auto object = self(x);
            if (!object || !x.arg(1)) return e_pointer;
            x.m.write<Va>(x.arg(1),0);
            const auto weak = create(x,*object->type,Role::Weak);
            if (!weak) return e_outofmemory;
            weak->target = object;
            x.m.write<Va>(x.arg(1),weak->base);
            return 0;
        }},
        {L,"Resolve",[](Context& x) -> Va {
            // (this, riid, IInspectable**): a dead object resolves to null.
            const auto weak = self(x);
            if (!weak || !x.arg(2)) return e_pointer;
            x.m.write<Va>(x.arg(2),0);
            const auto object = weak->target.lock();
            if (!object) return 0;
            {
                auto& s = state(x);
                std::lock_guard lock(s.mutex);
                if (!object->refs) return 0;
                ++object->refs;
            }
            const auto status = query(x,*object,x.arg(1),x.arg(2));
            drop(x,object);
            return status;
        }},

        {L,"HighContrast",[](Context& x) -> Va { return put(x,std::uint8_t(high_contrast(x))); }},
        {L,"HighContrastScheme",[](Context& x) -> Va {
            return x.arg(1) ? make_hstring(x,u"High Contrast Black",x.arg(1)) : e_pointer;
        }},
        {L,"HandPreference",[](Context& x) -> Va { return put(x,Dword(metric(x,46) ? 0 : 1)); }}, // SM_MENUDROPALIGNMENT
        {L,"CursorSize",[](Context& x) -> Va { return size(x,metric(x,13),metric(x,14)); }},
        {L,"ScrollBarSize",[](Context& x) -> Va { return size(x,metric(x,2),metric(x,3)); }},
        {L,"ScrollBarArrowSize",[](Context& x) -> Va { return size(x,metric(x,21),metric(x,20)); }},
        {L,"ScrollBarThumbBoxSize",[](Context& x) -> Va { return size(x,metric(x,10),metric(x,9)); }},
        {L,"MessageDuration",[](Context& x) -> Va { return put(x,Dword(5)); }}, // seconds
        {L,"AnimationsEnabled",[](Context& x) -> Va { return put(x,std::uint8_t(parameter(x,0x1042) != 0)); }},
        {L,"CaretBrowsingEnabled",[](Context& x) -> Va { return put(x,std::uint8_t(0)); }},
        {L,"CaretBlinkRate",[](Context& x) -> Va { return put(x,Dword(invoke(x,U,"GetCaretBlinkTime",{}))); }},
        {L,"CaretWidth",[](Context& x) -> Va { return put(x,Dword(1)); }},
        {L,"DoubleClickTime",[](Context& x) -> Va { return put(x,Dword(invoke(x,U,"GetDoubleClickTime",{}))); }},
        {L,"MouseHoverTime",[](Context& x) -> Va { return put(x,Dword(400)); }},
        {L,"UIElementColor",[](Context& x) -> Va {
            // (this, UIElementType, Color*): the first 13 are system colors
            constexpr std::array<std::uint8_t,13> system{2,1,15,18,9,17,13,14,26,3,19,5,8};
            if (x.arg32(1) >= system.size()) return e_invalidarg;
            if (!x.arg(2)) return e_pointer;
            const auto bgr = Dword(invoke(x,U,"GetSysColor",{system[x.arg32(1)]}));
            x.m.write(x.arg(2),color((bgr & 0xff) << 16 | (bgr & 0xff00) | (bgr >> 16 & 0xff)));
            return 0;
        }},
        {L,"TextScaleFactor",[](Context& x) -> Va { return put(x,1.0); }},
        {L,"AdvancedEffectsEnabled",[](Context& x) -> Va { return put(x,std::uint8_t(1)); }},
        {L,"GetColorValue",[](Context& x) -> Va {
            // (this, UIColorType, Color*): background, foreground, then the
            // accent and its shades from darkest to lightest.
            if (!x.arg(2)) return e_pointer;
            const auto kind = x.arg32(1);
            if (kind > 8) return e_invalidarg;
            if (kind > 1) {
                const auto bgr = palette(x)[8-kind];
                x.m.write(x.arg(2),color((bgr & 0xff) << 16 | (bgr & 0xff00) | (bgr >> 16 & 0xff)));
                return 0;
            }
            // Applications follow the user's light or dark preference.
            const auto names = CoreOps::scratch(x,512);
            const auto key = service::encoded(u"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",true);
            const auto value = service::encoded(u"AppsUseLightTheme",true);
            x.m.write(names.address+16,key.data(),key.size());
            x.m.write(names.address+256,value.data(),value.size());
            x.m.write<Dword>(names.address,1);
            x.m.write<Dword>(names.address+8,4);
            constexpr Va current_user = 0xffffffff80000001, dword_only = 0x10;
            const auto status = Dword(invoke(x,"advapi32.dll","RegGetValueW",
                {current_user,names.address+16,names.address+256,dword_only,0,names.address,names.address+8}));
            const bool light = status || x.m.read<Dword>(names.address);
            x.m.write(x.arg(2),color(light == (kind == 0) ? 0xffffff : 0));
            return 0;
        }},
    };
    return entries;
}

} // namespace transmute::win64
