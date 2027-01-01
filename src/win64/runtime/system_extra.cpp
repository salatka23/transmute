// System DLLs whose host-side resource does not exist for a guest process,
// following the Microsoft Learn reference for each function:
//  - mpr: no network provider is installed, so connections and resource
//    enumeration report ERROR_NO_NETWORK and local paths are not connected.
//  - winscard: the Smart Card service is not running.
//  - hid: no HID device can be opened, so device handles never qualify.
//  - urlmon: no URL moniker transport exists until host networking does.
//  - uiautomationcore: no UI Automation client is listening.
//  - oledlg: no OLE servers are registered; busy prompts are cancelled.
//  - Display drivers: there is no WDDM kernel-mode driver, so D3DKMT*
//    thunks report STATUS_NOT_SUPPORTED, display configuration queries
//    report ERROR_NOT_SUPPORTED and SetupAPI enumerates no display device
//    interfaces. Direct3D runtimes (e.g. DXVK) treat these as optional.
#include "win64/runtime/runtime.hpp"
#include "win64/runtime/vm.hpp"
#include "win64/runtime/locale.hpp"
#include "win64/runtime/text.hpp"
#include "win64/gui/message_acp.hpp"

#include <algorithm>
#include <cstdio>
#include <random>
#include <array>
#include <map>
#include <mutex>
#include <set>

namespace transmute::win64 {
namespace {

using Name = std::string_view;
struct Entry { Name library, name; };

constexpr Entry extra_entries[]{
    {"mpr.dll","WNetAddConnectionW"},{"mpr.dll","WNetAddConnectionA"},
    {"mpr.dll","WNetAddConnection2W"},{"mpr.dll","WNetAddConnection2A"},
    {"mpr.dll","WNetAddConnection3W"},{"mpr.dll","WNetAddConnection3A"},
    {"mpr.dll","WNetCancelConnectionW"},{"mpr.dll","WNetCancelConnectionA"},
    {"mpr.dll","WNetCancelConnection2W"},{"mpr.dll","WNetCancelConnection2A"},
    {"mpr.dll","WNetOpenEnumW"},{"mpr.dll","WNetOpenEnumA"},
    {"mpr.dll","WNetEnumResourceW"},{"mpr.dll","WNetEnumResourceA"},{"mpr.dll","WNetCloseEnum"},
    {"mpr.dll","WNetGetConnectionW"},{"mpr.dll","WNetGetConnectionA"},
    {"mpr.dll","WNetGetUniversalNameW"},{"mpr.dll","WNetGetUniversalNameA"},
    {"mpr.dll","WNetGetLastErrorW"},{"mpr.dll","WNetGetLastErrorA"},
    {"mpr.dll","WNetGetProviderNameW"},{"mpr.dll","WNetGetProviderNameA"},
    {"mpr.dll","WNetGetResourceInformationW"},{"mpr.dll","WNetGetResourceInformationA"},
    {"mpr.dll","WNetGetResourceParentW"},{"mpr.dll","WNetGetResourceParentA"},
    {"mpr.dll","WNetConnectionDialog"},{"mpr.dll","WNetConnectionDialog1W"},
    {"mpr.dll","WNetConnectionDialog1A"},{"mpr.dll","WNetDisconnectDialog"},
    {"mpr.dll","WNetDisconnectDialog1W"},{"mpr.dll","WNetDisconnectDialog1A"},
    {"mpr.dll","WNetGetUserW"},{"mpr.dll","WNetGetUserA"},
    {"mpr.dll","WNetUseConnectionW"},{"mpr.dll","WNetUseConnectionA"},
    {"mpr.dll","MultinetGetConnectionPerformanceW"},
    {"winscard.dll","SCardEstablishContext"},{"winscard.dll","SCardReleaseContext"},
    {"winscard.dll","SCardIsValidContext"},{"winscard.dll","SCardListReadersA"},
    {"winscard.dll","SCardListReadersW"},{"winscard.dll","SCardListReaderGroupsA"},
    {"winscard.dll","SCardListReaderGroupsW"},{"winscard.dll","SCardConnectA"},
    {"winscard.dll","SCardConnectW"},{"winscard.dll","SCardReconnect"},{"winscard.dll","SCardDisconnect"},
    {"winscard.dll","SCardBeginTransaction"},{"winscard.dll","SCardEndTransaction"},
    {"winscard.dll","SCardStatusA"},{"winscard.dll","SCardStatusW"},{"winscard.dll","SCardTransmit"},
    {"winscard.dll","SCardControl"},{"winscard.dll","SCardGetAttrib"},{"winscard.dll","SCardSetAttrib"},
    {"winscard.dll","SCardGetStatusChangeA"},{"winscard.dll","SCardGetStatusChangeW"},
    {"winscard.dll","SCardCancel"},{"winscard.dll","SCardFreeMemory"},
    {"winscard.dll","SCardAccessStartedEvent"},{"winscard.dll","SCardReleaseStartedEvent"},
    {"hid.dll","HidD_GetHidGuid"},{"hid.dll","HidD_GetAttributes"},{"hid.dll","HidD_GetFeature"},
    {"hid.dll","HidD_SetFeature"},{"hid.dll","HidD_GetInputReport"},{"hid.dll","HidD_SetOutputReport"},
    {"hid.dll","HidD_GetPreparsedData"},{"hid.dll","HidD_FreePreparsedData"},
    {"hid.dll","HidD_GetProductString"},{"hid.dll","HidD_GetManufacturerString"},
    {"hid.dll","HidD_GetSerialNumberString"},{"hid.dll","HidD_GetIndexedString"},
    {"hid.dll","HidD_SetNumInputBuffers"},{"hid.dll","HidD_GetNumInputBuffers"},
    {"hid.dll","HidD_FlushQueue"},{"hid.dll","HidP_GetCaps"},
    {"urlmon.dll","CoInternetGetSession"},{"urlmon.dll","URLDownloadToFileW"},
    {"urlmon.dll","URLDownloadToFileA"},{"urlmon.dll","URLDownloadToCacheFileW"},
    {"urlmon.dll","URLDownloadToCacheFileA"},{"urlmon.dll","URLOpenBlockingStreamW"},
    {"urlmon.dll","URLOpenBlockingStreamA"},{"urlmon.dll","CreateURLMoniker"},
    {"urlmon.dll","CreateURLMonikerEx"},{"urlmon.dll","IsValidURL"},
    {"uiautomationcore.dll","UiaClientsAreListening"},{"uiautomationcore.dll","UiaReturnRawElementProvider"},
    {"uiautomationcore.dll","UiaHostProviderFromHwnd"},{"uiautomationcore.dll","UiaRaiseAutomationEvent"},
    {"uiautomationcore.dll","UiaRaiseStructureChangedEvent"},
    {"uiautomationcore.dll","UiaRaiseAutomationPropertyChangedEvent"},
    {"uiautomationcore.dll","UiaRaiseNotificationEvent"},
    {"uiautomationcore.dll","UiaGetReservedNotSupportedValue"},
    {"uiautomationcore.dll","UiaGetReservedMixedAttributeValue"},
    {"uiautomationcore.dll","UiaDisconnectProvider"},{"uiautomationcore.dll","UiaDisconnectAllProviders"},
    {"shlwapi.dll","SHGetValueW"},{"shlwapi.dll","SHGetValueA"},{"shlwapi.dll","SHSetValueW"},
    {"shlwapi.dll","SHSetValueA"},{"shlwapi.dll","SHQueryValueExW"},{"shlwapi.dll","SHQueryValueExA"},
    {"shlwapi.dll","SHRegGetValueW"},{"shlwapi.dll","SHRegGetValueA"},{"shlwapi.dll","SHDeleteKeyW"},
    {"shlwapi.dll","SHDeleteKeyA"},{"shlwapi.dll","SHDeleteValueW"},{"shlwapi.dll","SHDeleteValueA"},
    {"shlwapi.dll","SHDeleteEmptyKeyW"},{"shlwapi.dll","SHDeleteEmptyKeyA"},
    {"shlwapi.dll","SHRegGetUSValueW"},{"shlwapi.dll","SHRegGetUSValueA"},
    {"shlwapi.dll","SHRegGetBoolUSValueW"},{"shlwapi.dll","SHRegGetBoolUSValueA"},
    {"shlwapi.dll","SHEnumKeyExW"},{"shlwapi.dll","SHEnumKeyExA"},{"shlwapi.dll","SHEnumValueW"},
    {"shlwapi.dll","SHEnumValueA"},{"shlwapi.dll","SHQueryInfoKeyW"},{"shlwapi.dll","SHQueryInfoKeyA"},
    {"shlwapi.dll","StrCmpLogicalW"},{"shlwapi.dll","StrRStrIW"},{"shlwapi.dll","StrRStrIA"},
    {"shlwapi.dll","UrlIsW"},{"shlwapi.dll","UrlIsA"},{"shlwapi.dll","SHAutoComplete"},
    {"oledlg.dll","OleUIBusyW"},{"oledlg.dll","OleUIBusyA"},{"oledlg.dll","OleUIInsertObjectW"},
    {"oledlg.dll","OleUIInsertObjectA"},{"oledlg.dll","OleUIPasteSpecialW"},{"oledlg.dll","OleUIPasteSpecialA"},
    {"oledlg.dll","OleUIEditLinksW"},{"oledlg.dll","OleUIEditLinksA"},{"oledlg.dll","OleUIChangeIconW"},
    {"oledlg.dll","OleUIChangeIconA"},{"oledlg.dll","OleUIConvertW"},{"oledlg.dll","OleUIConvertA"},
    {"oledlg.dll","OleUIObjectPropertiesW"},{"oledlg.dll","OleUIObjectPropertiesA"},
    {"oledlg.dll","OleUIChangeSourceW"},{"oledlg.dll","OleUIChangeSourceA"},
    {"user32.dll","GetDisplayConfigBufferSizes"},{"user32.dll","QueryDisplayConfig"},
    {"user32.dll","DisplayConfigGetDeviceInfo"},{"user32.dll","DisplayConfigSetDeviceInfo"},
    {"setupapi.dll","SetupDiGetClassDevsW"},{"setupapi.dll","SetupDiGetClassDevsA"},
    {"setupapi.dll","SetupDiEnumDeviceInterfaces"},{"setupapi.dll","SetupDiEnumDeviceInfo"},
    {"setupapi.dll","SetupDiGetDeviceInterfaceDetailW"},{"setupapi.dll","SetupDiGetDeviceInterfaceDetailA"},
    {"setupapi.dll","SetupDiOpenDevRegKey"},{"setupapi.dll","SetupDiDestroyDeviceInfoList"},
    {"setupapi.dll","SetupDiGetDeviceRegistryPropertyW"},{"setupapi.dll","SetupDiGetDeviceRegistryPropertyA"},
    {"setupapi.dll","SetupDiGetDeviceInstanceIdW"},{"setupapi.dll","SetupDiGetDeviceInstanceIdA"},
    {"setupapi.dll","SetupDiChangeState"},{"setupapi.dll","SetupDiSetClassInstallParamsW"},
    {"setupapi.dll","SetupDiSetClassInstallParamsA"},
    {"setupapi.dll","CM_Locate_DevNodeW"},{"setupapi.dll","CM_Get_Child"},{"setupapi.dll","CM_Get_Parent"},
    {"setupapi.dll","CM_Get_Sibling"},{"setupapi.dll","CM_Get_Device_IDA"},{"setupapi.dll","CM_Get_Device_IDW"},
    {"setupapi.dll","CM_Get_Device_ID_ListA"},{"setupapi.dll","CM_Get_Device_ID_ListW"},
    {"setupapi.dll","CM_Get_Device_ID_List_SizeA"},{"setupapi.dll","CM_Get_Device_ID_List_SizeW"},
    {"setupapi.dll","CM_Get_DevNode_Status"},{"setupapi.dll","CM_Get_DevNode_Registry_PropertyA"},
    {"setupapi.dll","CM_Get_DevNode_Registry_PropertyW"},
    {"cfgmgr32.dll","CM_Locate_DevNodeW"},{"cfgmgr32.dll","CM_Get_Child"},{"cfgmgr32.dll","CM_Get_Parent"},
    {"cfgmgr32.dll","CM_Get_Sibling"},{"cfgmgr32.dll","CM_Get_Device_IDA"},{"cfgmgr32.dll","CM_Get_Device_IDW"},
    {"cfgmgr32.dll","CM_Get_Device_ID_ListA"},{"cfgmgr32.dll","CM_Get_Device_ID_ListW"},
    {"cfgmgr32.dll","CM_Get_Device_ID_List_SizeA"},{"cfgmgr32.dll","CM_Get_Device_ID_List_SizeW"},
    {"cfgmgr32.dll","CM_Get_DevNode_Status"},{"cfgmgr32.dll","CM_Get_DevNode_Registry_PropertyA"},
    {"cfgmgr32.dll","CM_Get_DevNode_Registry_PropertyW"},
    {"kernel32.dll","ProcessIdToSessionId"},{"kernel32.dll","WTSGetActiveConsoleSessionId"},
    {"advapi32.dll","AllocateLocallyUniqueId"},
    {"rpcrt4.dll","UuidCreate"},{"rpcrt4.dll","UuidCreateSequential"},{"rpcrt4.dll","UuidCreateNil"},
    {"rpcrt4.dll","UuidIsNil"},{"rpcrt4.dll","UuidEqual"},{"rpcrt4.dll","UuidCompare"},
    {"rpcrt4.dll","UuidToStringA"},{"rpcrt4.dll","UuidToStringW"},{"rpcrt4.dll","UuidFromStringA"},
    {"rpcrt4.dll","UuidFromStringW"},{"rpcrt4.dll","RpcStringFreeA"},{"rpcrt4.dll","RpcStringFreeW"},
};

// Every kernel-mode thunk of the display driver interface lives in gdi32.
bool kernel_thunk(std::string_view library, std::string_view name) {
    return library == "gdi32.dll" && name.starts_with("D3DKMT") && name.size() > 6;
}

constexpr unsigned no_network = 1222, not_connected = 2250, no_more_items = 259;
constexpr unsigned scard_no_service = 0x8010001du, scard_invalid_handle = 0x80100003u;
constexpr unsigned hresult_fail = 0x80004005u, not_implemented = 0x80004001u, invalid_arg = 0x80070057u;
constexpr unsigned oleui_cancel = 2;

} // namespace

bool Runtime::system_extra_export(std::string_view library, std::string_view name) {
    return kernel_thunk(library,name) ||
           std::ranges::any_of(extra_entries,[&](const Entry& e) { return e.library == library && e.name == name; });
}

Va Runtime::smartcard_data(std::string_view name) {
    std::lock_guard lock(crt_mutex_);
    auto& data = crt_data_[std::string("winscard!")+std::string(name)];
    if (!data) {
        // SCARD_IO_REQUEST {dwProtocol, cbPciLength}.
        data = vm_.allocate(8,true);
        if (!data) throw std::runtime_error("smart card PCI allocation failed");
        const unsigned protocol = name == "g_rgSCardT0Pci" ? 1 : name == "g_rgSCardT1Pci" ? 2 : 0x10000;
        memory_.write(data,std::array<unsigned,2>{protocol,8});
    }
    return data;
}

namespace {
struct RichId { std::string_view name; std::array<std::uint8_t,16> id; };
constexpr RichId rich_ids[]{
    {"IID_IRichEditOle",{0x00,0x0d,0x02,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46}},
    {"IID_IRichEditOleCallback",{0x03,0x0d,0x02,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46}},
    {"IID_ITextServices",{0x40,0xf7,0x33,0x8d,0x58,0xcf,0xce,0x11,0xa8,0x9d,0,0xaa,0,0x6c,0xad,0xc5}},
    {"IID_ITextHost",{0xf4,0x70,0xe6,0x13,0x5a,0x1a,0xcf,0x11,0xab,0xeb,0,0xaa,0,0xb6,0x5e,0xa1}},
    {"IID_ITextHost2",{0xf5,0x70,0xe6,0x13,0x5a,0x1a,0xcf,0x11,0xab,0xeb,0,0xaa,0,0xb6,0x5e,0xa1}}
};
}

bool Runtime::is_richedit_data(std::string_view library, std::string_view name) {
    return (library == "riched20.dll" || library == "msftedit.dll") &&
           std::ranges::any_of(rich_ids,[&](const RichId& id) { return id.name == name; });
}

Va Runtime::richedit_data(std::string_view name) {
    std::lock_guard lock(crt_mutex_);
    auto& data = crt_data_["riched20!"+std::string(name)];
    if (!data) {
        data = vm_.allocate(16,true);
        if (!data) throw std::runtime_error("RichEdit identifier allocation failed");
        memory_.write(data,std::ranges::find(rich_ids,name,&RichId::name)->id);
    }
    return data;
}

std::optional<Va> Runtime::system_extra_api(std::string_view library, std::string_view name, Call& c,
                                            GuestThread& t) {
    if (!system_extra_export(library,name)) return std::nullopt;
    auto& m = c.memory;
    const bool wide = !name.ends_with('A');
    auto fail = [&](unsigned code) -> Va { c.error(code); return code; };

    if (library == "shlwapi.dll" && name.starts_with("SH") && name != "SHAutoComplete") {
        // Registry helpers built on the advapi32 registry. They return
        // the registry status directly, as the Reg* functions do.
        const char suffix = wide ? 'W' : 'A';
        auto reg = [&](std::string base, std::initializer_list<Va> list) -> Va {
            base.push_back(suffix);
            std::vector<Va> args(list);
            Call proxy(memory_,args);
            return registry_.dispatch(base,proxy,t.cpu.gs_base).value_or(1);
        };
        auto plain = [&](std::string base, std::initializer_list<Va> list) -> Va {
            std::vector<Va> args(list);
            Call proxy(memory_,args);
            return registry_.dispatch(base,proxy,t.cpu.gs_base).value_or(1);
        };
        constexpr Va any_type = 0xffff, set_value = 2;
        auto with_key = [&](Va root, Va subkey, Va access, bool create, auto&& use) -> Va {
            const bool empty = !subkey || (wide ? !m.read<char16_t>(subkey) : !m.read<char>(subkey));
            if (empty) return use(root);
            auto cell = scratch(16);
            const Va status = create ? reg("RegCreateKeyEx",{root,subkey,0,0,0,access,0,cell.address,0})
                                     : reg("RegOpenKeyEx",{root,subkey,0,access,cell.address});
            if (status) return status;
            const auto key = m.read<Va>(cell.address);
            const auto result = use(key);
            plain("RegCloseKey",{key});
            return result;
        };
        if (name.starts_with("SHGetValue"))
            return reg("RegGetValue",{c.arg(0),c.arg(1),c.arg(2),any_type,c.arg(3),c.arg(4),c.arg(5)});
        if (name.starts_with("SHQueryValueEx"))
            return reg("RegGetValue",{c.arg(0),0,c.arg(1),any_type,c.arg(3),c.arg(4),c.arg(5)});
        // SRRF_RT_REG_EXPAND_SZ needs SRRF_NOEXPAND.
        if (name.starts_with("SHRegGetValue") && (c.arg(3) & 0x10000004) == 4 && (c.arg(3) & any_type) != any_type) return 87;
        if (name.starts_with("SHRegGetValue"))
            return reg("RegGetValue",{c.arg(0),c.arg(1),c.arg(2),c.arg(3),c.arg(4),c.arg(5),c.arg(6)});
        if (name.starts_with("SHSetValue"))
            return with_key(c.arg(0),c.arg(1),set_value,true,[&](Va key) {
                return reg("RegSetValueEx",{key,c.arg(2),0,c.arg(3),c.arg(4),c.arg(5)}); });
        if (name.starts_with("SHDeleteKey")) return reg("RegDeleteTree",{c.arg(0),c.arg(1)});
        if (name.starts_with("SHDeleteEmptyKey")) return reg("RegDeleteKey",{c.arg(0),c.arg(1)});
        if (name.starts_with("SHDeleteValue"))
            return with_key(c.arg(0),c.arg(1),set_value,false,[&](Va key) {
                return reg("RegDeleteValue",{key,c.arg(2)}); });
        if (name.starts_with("SHEnumKeyEx")) return reg("RegEnumKeyEx",{c.arg(0),c.arg(1),c.arg(2),c.arg(3),0,0,0,0});
        if (name.starts_with("SHEnumValue"))
            return reg("RegEnumValue",{c.arg(0),c.arg(1),c.arg(2),c.arg(3),0,c.arg(4),c.arg(5),c.arg(6)});
        if (name.starts_with("SHQueryInfoKey"))
            return reg("RegQueryInfoKey",{c.arg(0),0,0,0,c.arg(1),c.arg(2),0,c.arg(3),c.arg(4),0,0,0});
        if (name.starts_with("SHRegGetUSValue")) {
            // HKCU first unless ignored, then HKLM, then the caller's default.
            const Va size = c.arg(4);
            const auto capacity = size ? m.read<std::uint32_t>(size) : 0u;
            Va status = 2;
            for (Va root : {Va{0x80000001},Va{0x80000002}}) {
                if (root == 0x80000001 && static_cast<std::uint32_t>(c.arg(5))) continue;
                if (size) m.write<std::uint32_t>(size,capacity);
                status = reg("RegGetValue",{root,c.arg(0),c.arg(1),any_type,c.arg(2),c.arg(3),size});
                if (!status || status == 234) return status;
            }
            const Va fallback = c.arg(6);
            const auto fallback_size = static_cast<std::uint32_t>(c.arg(7));
            if (!fallback || !fallback_size) return status;
            if (size) m.write<std::uint32_t>(size,fallback_size);
            if (c.arg(3)) {
                if (capacity < fallback_size) return 234;
                std::vector<std::uint8_t> bytes(fallback_size);
                m.read(fallback,bytes.data(),bytes.size());
                m.write(c.arg(3),bytes.data(),bytes.size());
            }
            return 0;
        }
        if (name.starts_with("SHRegGetBoolUSValue")) {
            auto data = scratch(64);
            const Va type = data.address, size = data.address+4, value = data.address+8;
            for (Va root : {Va{0x80000001},Va{0x80000002}}) {
                if (root == 0x80000001 && static_cast<std::uint32_t>(c.arg(2))) continue;
                m.write<std::uint32_t>(size,48);
                if (reg("RegGetValue",{root,c.arg(0),c.arg(1),any_type,type,value,size})) continue;
                if (m.read<std::uint32_t>(type) == 4) return m.read<std::uint32_t>(value) != 0;
                std::u16string text = wide ? c.wide(value,24) : acp::decode(c.narrow(value,48));
                for (auto& ch : text) if (ch >= u'A' && ch <= u'Z') ch += 32;
                if (text == u"yes" || text == u"true" || text == u"1") return 1;
                if (text == u"no" || text == u"false" || text == u"0") return 0;
            }
            return static_cast<std::uint32_t>(c.arg(3)) != 0;
        }
        return std::nullopt;
    }
    if (library == "shlwapi.dll") {
        auto read = [&](Va address) { return wide ? c.wide(address) : acp::decode(c.narrow(address)); };
        auto fold = [](char16_t ch) -> char16_t { return ch >= u'A' && ch <= u'Z' ? ch+32 : ch; };
        if (name == "SHAutoComplete") return not_implemented; // no autocomplete source is attached
        if (name == "StrCmpLogicalW") {
            // Natural order: digit runs compare by value, other text without case.
            const auto a = c.arg(0) ? c.wide(c.arg(0)) : std::u16string{};
            const auto b = c.arg(1) ? c.wide(c.arg(1)) : std::u16string{};
            auto digit = [](char16_t ch) { return ch >= u'0' && ch <= u'9'; };
            std::size_t i = 0, j = 0;
            while (i < a.size() && j < b.size()) {
                if (digit(a[i]) && digit(b[j])) {
                    while (i < a.size() && a[i] == u'0') ++i;
                    while (j < b.size() && b[j] == u'0') ++j;
                    std::size_t ei = i, ej = j;
                    while (ei < a.size() && digit(a[ei])) ++ei;
                    while (ej < b.size() && digit(b[ej])) ++ej;
                    if (ei-i != ej-j) return ei-i < ej-j ? ~Va{} : 1;
                    for (; i < ei; ++i, ++j) if (a[i] != b[j]) return a[i] < b[j] ? ~Va{} : 1;
                    continue;
                }
                const auto x = fold(a[i]), y = fold(b[j]);
                if (x != y) return x < y ? ~Va{} : 1;
                ++i; ++j;
            }
            if (i < a.size()) return 1;
            if (j < b.size()) return ~Va{};
            return 0;
        }
        if (name.starts_with("StrRStrI")) {
            if (!c.arg(0) || !c.arg(2)) return 0;
            const auto source = read(c.arg(0)), search = read(c.arg(2));
            std::size_t end = source.size();
            if (c.arg(1)) {
                if (wide) end = (c.arg(1)-c.arg(0))/2;
                else end = acp::decode(std::string(c.narrow(c.arg(0)).substr(0,c.arg(1)-c.arg(0)))).size();
                end = std::min(end,source.size());
            }
            // The match starts before the end. It may go on behind it.
            if (search.empty() || search.size() > source.size()) return 0;
            for (std::size_t at = std::min(end,source.size()-search.size()+1); at-- > 0;) {
                bool match = true;
                for (std::size_t k = 0; k < search.size() && match; ++k) match = fold(source[at+k]) == fold(search[k]);
                if (!match) continue;
                if (wide) return c.arg(0)+2*at;
                return c.arg(0)+acp::encode(source.substr(0,at)).size();
            }
            return 0;
        }
        if (name.starts_with("UrlIs")) {
            if (!c.arg(0)) return 0;
            auto url = read(c.arg(0));
            std::u16string lower = url;
            for (auto& ch : lower) ch = fold(ch);
            const auto colon = lower.find(u':');
            const bool scheme = colon != std::u16string::npos && colon > 1 &&
                std::all_of(lower.begin(),lower.begin()+colon,[](char16_t ch) {
                    return (ch >= u'a' && ch <= u'z') || (ch >= u'0' && ch <= u'9') || ch == u'+' || ch == u'-' || ch == u'.'; });
            const auto prefix = scheme ? lower.substr(0,colon) : std::u16string{};
            switch (static_cast<unsigned>(c.arg(1))) {
            case 0: return scheme;                                                          // URLIS_URL
            case 1: return prefix == u"mailto" || prefix == u"javascript" ||
                           prefix == u"vbscript" || prefix == u"about" || prefix == u"shell"; // URLIS_OPAQUE
            case 2: return prefix == u"mailto" || prefix == u"javascript" || prefix == u"about"; // URLIS_NOHISTORY
            case 3: return prefix == u"file";                                                // URLIS_FILEURL
            case 4: return scheme && prefix != u"file";                                      // URLIS_APPLIABLE
            case 5: return url.ends_with(u'/') || url.ends_with(u'\\');                    // URLIS_DIRECTORY
            case 6: return url.find(u'?') != std::u16string::npos;                           // URLIS_HASQUERY
            default: return 0;
            }
        }
        return std::nullopt;
    }

    if (library == "mpr.dll") {
        static std::mutex network_mutex;
        static std::set<Va> network_enums;
        static Va next_enum = 0x7e5c0000;
        // MPR functions return the error and also set it as last error.
        if (name.starts_with("WNetOpenEnum")) {
            const auto scope = static_cast<unsigned>(c.arg(0));
            if (!c.arg(4)) return fail(87);
            if (scope != 1 && scope != 3 && scope != 5) return fail(no_network); // not CONNECTED/REMEMBERED/CONTEXT
            std::lock_guard lock(network_mutex);
            const auto handle = next_enum += 4;
            network_enums.insert(handle);
            m.write<Va>(c.arg(4),handle);
            return 0;
        }
        if (name.starts_with("WNetEnumResource")) {
            std::lock_guard lock(network_mutex);
            if (!network_enums.contains(c.arg(0))) return fail(6);
            if (c.arg(1)) m.write<unsigned>(c.arg(1),0);
            return fail(no_more_items);
        }
        if (name == "WNetCloseEnum") {
            std::lock_guard lock(network_mutex);
            if (!network_enums.erase(c.arg(0))) return fail(6);
            return 0;
        }
        if (name.starts_with("WNetGetConnection") || name.starts_with("WNetGetUniversalName") ||
            name.starts_with("WNetCancelConnection")) return fail(not_connected);
        if (name.starts_with("WNetGetLastError")) {
            // No provider has reported an extended error.
            if (c.arg(0)) m.write<unsigned>(c.arg(0),0);
            if (c.arg(1) && c.arg(2)) { if (wide) m.write<char16_t>(c.arg(1),0); else m.write<char>(c.arg(1),0); }
            if (c.arg(3) && c.arg(4)) { if (wide) m.write<char16_t>(c.arg(3),0); else m.write<char>(c.arg(3),0); }
            return 0;
        }
        if (name.starts_with("WNetGetUser")) {
            if (!c.arg(2)) return fail(87);
            if (c.arg(0)) {
                const auto local = wide ? c.wide(c.arg(0)) : acp::decode(c.narrow(c.arg(0)));
                if (!local.empty()) return fail(not_connected);
            }
            const std::u16string user = u"Transmute";
            const auto capacity = m.read<unsigned>(c.arg(2));
            if (!c.arg(1) || capacity <= user.size()) {
                m.write<unsigned>(c.arg(2),static_cast<unsigned>(user.size()+1));
                return fail(234); // ERROR_MORE_DATA
            }
            if (wide) m.write(c.arg(1),user.c_str(),2*(user.size()+1));
            else m.write(c.arg(1),"Transmute",10);
            return 0;
        }
        if (name == "MultinetGetConnectionPerformanceW") return fail(not_connected);
        return fail(no_network);
    }
    if (library == "winscard.dll") {
        // SCARD return codes are LONG results; last error is not set.
        if (name == "SCardEstablishContext") {
            if (c.arg(3)) m.write<Va>(c.arg(3),0);
            return scard_no_service;
        }
        if (name.starts_with("SCardListReader")) return scard_no_service;
        if (name == "SCardAccessStartedEvent") { c.error(1062); return 0; } // ERROR_SERVICE_NOT_ACTIVE
        if (name == "SCardReleaseStartedEvent") return 0;
        return scard_invalid_handle;
    }
    if (library == "hid.dll") {
        if (name == "HidD_GetHidGuid") {
            // GUID_DEVINTERFACE_HID {4D1E55B2-F16F-11CF-88CB-001111000030}
            constexpr std::array<std::uint8_t,16> guid{0xb2,0x55,0x1e,0x4d,0x6f,0xf1,0xcf,0x11,
                                                      0x88,0xcb,0x00,0x11,0x11,0x00,0x00,0x30};
            m.write(c.arg(0),guid);
            return 0;
        }
        if (name == "HidP_GetCaps") return 0xc0110001u; // HIDP_STATUS_INVALID_PREPARSED_DATA
        if (name == "HidD_FreePreparsedData") { c.error(87); return 0; }
        c.error(1); // ERROR_INVALID_FUNCTION: the handle is not a HID collection
        return 0;
    }
    if (library == "urlmon.dll") {
        if (name == "IsValidURL") return 0x80004005u; // S_FALSE is 1; any failure means not checked
        if (name == "CoInternetGetSession" || name.starts_with("CreateURLMoniker")) {
            if (name == "CoInternetGetSession" && c.arg(1)) m.write<Va>(c.arg(1),0);
            return not_implemented;
        }
        return 0x800c0008u; // INET_E_DOWNLOAD_FAILURE
    }
    if (library == "uiautomationcore.dll") {
        if (name == "UiaClientsAreListening") return 0;
        if (name == "UiaReturnRawElementProvider") return 0;
        if (name == "UiaHostProviderFromHwnd") {
            if (c.arg(1)) m.write<Va>(c.arg(1),0);
            return c.arg(0) && c.arg(1) ? not_implemented : invalid_arg;
        }
        if (name.starts_with("UiaGetReserved")) {
            if (c.arg(0)) m.write<Va>(c.arg(0),0);
            return not_implemented;
        }
        return 0; // raising events with no listening client succeeds
    }
    if (library == "oledlg.dll") {
        if (!c.arg(0)) return 116; // OLEUI_ERR_STRUCTURENULL
        return oleui_cancel;
    }
    if (kernel_thunk(library,name)) return 0xc00000bbu; // STATUS_NOT_SUPPORTED
    if (library == "user32.dll") return 50;                // ERROR_NOT_SUPPORTED: no WDDM driver
    if (name.starts_with("CM_")) {
        using Dword = std::uint32_t;
        // The device tree holds only its root, HTREE\ROOT\0 (devnode 1):
        // no removable, USB or storage device is present. Results are
        // CONFIGRET codes.
        constexpr Va success = 0, bad_flag = 4, bad_devnode = 5, bad_pointer = 3, no_devnode = 0x0d,
                     small = 0x1a, no_value = 0x25;
        constexpr std::u16string_view root = u"HTREE\\ROOT\\0";
        constexpr Va root_node = 1;
        const bool narrow = name.ends_with('A');
        auto put = [&](Va buffer, std::u16string_view text) {
            if (narrow) { for (std::size_t i = 0; i < text.size(); ++i) m.write<char>(buffer + i, char(text[i])); }
            else m.write(buffer, text.data(), text.size() * 2);
        };
        if (name == "CM_Locate_DevNodeW") {
            if (!c.arg(0)) return bad_pointer;
            if (Dword(c.arg(2)) & ~7u) return bad_flag;
            const auto id = c.arg(1) ? c.wide(c.arg(1)) : std::u16string{};
            m.write<Dword>(c.arg(0), 0);
            auto folded = [](std::u16string text) {
                for (auto& ch : text) if (ch >= u'a' && ch <= u'z') ch -= 32;
                return text;
            };
            if (!id.empty() && folded(id) != folded(std::u16string(root))) return no_devnode;
            m.write<Dword>(c.arg(0), Dword(root_node));
            return success;
        }
        if (name == "CM_Get_Child" || name == "CM_Get_Parent" || name == "CM_Get_Sibling") {
            if (!c.arg(0)) return bad_pointer;
            m.write<Dword>(c.arg(0), 0);
            return Dword(c.arg(1)) == root_node ? no_devnode : bad_devnode;
        }
        if (name.starts_with("CM_Get_Device_ID_List")) {
            // A filter names an enumerator, service or class: none has a
            // device. Without one the list is the root alone.
            const bool sized = name.starts_with("CM_Get_Device_ID_List_Size");
            const auto filter = c.arg(sized ? 1 : 0);
            const auto flags = Dword(c.arg(sized ? 2 : 3));
            const std::u16string list = filter && flags ? std::u16string(1, u'\0')
                                                        : std::u16string(root) + std::u16string(2, u'\0');
            if (sized) {
                if (!c.arg(0)) return bad_pointer;
                m.write<Dword>(c.arg(0), Dword(list.size()));
                return success;
            }
            if (!c.arg(1)) return bad_pointer;
            if (Dword(c.arg(2)) < list.size()) return small;
            put(c.arg(1), list);
            return success;
        }
        if (name.starts_with("CM_Get_Device_ID")) {
            if (Dword(c.arg(0)) != root_node) return bad_devnode;
            if (!c.arg(1)) return bad_pointer;
            const auto capacity = Dword(c.arg(2));
            if (capacity < root.size()) return small;
            put(c.arg(1), root);
            if (capacity > root.size()) put(c.arg(1) + root.size() * (narrow ? 1 : 2), std::u16string_view(u"\0", 1));
            return success;
        }
        if (name == "CM_Get_DevNode_Status") {
            if (!c.arg(0) || !c.arg(1)) return bad_pointer;
            if (Dword(c.arg(2)) != root_node) return bad_devnode;
            m.write<Dword>(c.arg(0), 0x0000000b); // DN_ROOT_ENUMERATED | DN_DRIVER_LOADED | DN_STARTED
            m.write<Dword>(c.arg(1), 0);
            return success;
        }
        if (name.starts_with("CM_Get_DevNode_Registry_Property")) {
            if (Dword(c.arg(0)) != root_node) return bad_devnode;
            if (!c.arg(4)) return bad_pointer;
            return no_value;
        }
    }
    if (library == "setupapi.dll") {
        static std::mutex device_mutex;
        static std::set<Va> device_sets;
        static Va next_device_set = 0x7e5d0000;
        std::lock_guard lock(device_mutex);
        if (name.starts_with("SetupDiGetClassDevs")) {
            // An empty device information set: no device class has members.
            device_sets.insert(next_device_set);
            const auto set = next_device_set;
            next_device_set += 0x10;
            return set;
        }
        if (name == "SetupDiDestroyDeviceInfoList") return device_sets.erase(c.arg(0)) ? 1 : (c.error(6), 0);
        if (!device_sets.contains(c.arg(0))) {
            c.error(6);
            return name == "SetupDiOpenDevRegKey" ? ~Va{} : 0;
        }
        if (name.starts_with("SetupDiEnumDevice")) {
            c.error(no_more_items);
            return 0;
        }
        c.error(87); // no element of an empty set can be named
        return name == "SetupDiOpenDevRegKey" ? ~Va{} : 0;
    }
    if (name == "WTSGetActiveConsoleSessionId") return 1; // the interactive session below
    if (name == "ProcessIdToSessionId") {
        // Every guest process runs in the interactive session.
        if (!c.arg(1)) return fail(998), 0;
        m.write<std::uint32_t>(c.arg(1),1);
        return 1;
    }
    if (name == "AllocateLocallyUniqueId") {
        if (!c.arg(0)) return fail(998), 0;
        static std::mutex luid_mutex;
        static std::uint64_t next_luid = 0x10000;
        std::lock_guard lock(luid_mutex);
        m.write<std::uint64_t>(c.arg(0),next_luid++);
        return 1;
    }
    if (library == "mlang.dll") {
        // LcidToRfc1766(lcid, buffer, characters): the lower-case RFC 1766
        // tag of a locale, from the locale name.
        const auto out = c.arg(1);
        const auto capacity = static_cast<int>(c.arg(2));
        if (!out || capacity <= 0) return Va{0x80070057};
        auto cell = scratch(170);
        std::vector<Va> args{std::uint32_t(c.arg(0)),cell.address,85,0};
        Call proxy(memory_,args);
        if (!Locale::dispatch("LCIDToLocaleName",proxy).value_or(0)) return Va{0x80004005};
        std::u16string tag = c.wide(cell.address,85);
        for (auto& ch : tag) ch = Text::change_case(ch,false);
        const auto count = std::min<std::size_t>(tag.size(),std::size_t(capacity) - 1);
        for (std::size_t i = 0; i <= count; ++i) {
            const char16_t ch = i < count ? tag[i] : 0;
            if (wide) m.write<char16_t>(out + 2*i,ch);
            else m.write<char>(out + i,static_cast<char>(ch));
        }
        return count < tag.size() ? Va{0x80004005} : Va{0};
    }
    if (library == "rpcrt4.dll") {
        // UUIDs as described for the RPC runtime. Statuses are RPC_STATUS
        // values; a null UUID pointer stands for the nil UUID.
        using Uuid = std::array<std::uint8_t,16>;
        constexpr unsigned rpc_ok = 0, invalid_string = 1705;
        auto load = [&](Va at) { return at ? m.read<Uuid>(at) : Uuid{}; };
        auto set_status = [&](Va at, unsigned code) { if (at) m.write<unsigned>(at,code); };
        auto compare = [&](const Uuid& a, const Uuid& b) -> int {
            auto field = [](const Uuid& u, unsigned at, unsigned bytes) {
                std::uint32_t v = 0;
                for (unsigned i = bytes; i--;) v = v << 8 | u[at+i];
                return v;
            };
            constexpr std::array<std::pair<unsigned,unsigned>,3> fields{{{0,4},{4,2},{6,2}}};
            for (auto [at,bytes] : fields)
                if (field(a,at,bytes) != field(b,at,bytes)) return field(a,at,bytes) < field(b,at,bytes) ? -1 : 1;
            for (unsigned i = 8; i < 16; ++i)
                if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
            return 0;
        };
        if (name == "UuidCreate" || name == "UuidCreateSequential") {
            if (!c.arg(0)) return 87; // RPC_S_INVALID_ARG
            Uuid result{};
            std::random_device random;
            for (auto& byte : result) byte = static_cast<std::uint8_t>(random());
            result[7] = (result[7] & 15) | 0x40;
            result[8] = (result[8] & 63) | 0x80;
            m.write(c.arg(0),result);
            return rpc_ok;
        }
        if (name == "UuidCreateNil") { m.write(c.arg(0),Uuid{}); return rpc_ok; }
        if (name == "UuidIsNil") { set_status(c.arg(1),rpc_ok); return load(c.arg(0)) == Uuid{}; }
        if (name == "UuidEqual" || name == "UuidCompare") {
            set_status(c.arg(2),rpc_ok);
            const int order = compare(load(c.arg(0)),load(c.arg(1)));
            return name == "UuidEqual" ? Va(order == 0) : Va(std::uint32_t(order));
        }
        if (name.starts_with("RpcStringFree")) {
            if (!c.arg(0)) return 87;
            if (const auto text = m.read<Va>(c.arg(0))) vm_.release(text);
            m.write<Va>(c.arg(0),0);
            return rpc_ok;
        }
        if (name.starts_with("UuidToString")) {
            if (!c.arg(1)) return 87;
            const auto u = load(c.arg(0));
            char text[37];
            std::snprintf(text,sizeof text,"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                          u[3],u[2],u[1],u[0],u[5],u[4],u[7],u[6],u[8],u[9],u[10],u[11],u[12],u[13],u[14],u[15]);
            const Va unit = wide ? 2 : 1;
            const auto out = vm_.allocate(37*unit,true);
            if (!out) return 14; // RPC_S_OUT_OF_MEMORY
            for (unsigned i = 0; i < 36; ++i) {
                if (wide) m.write<char16_t>(out+2*i,char16_t(text[i]));
                else m.write<char>(out+i,text[i]);
            }
            m.write<Va>(c.arg(1),out);
            return rpc_ok;
        }
        if (name.starts_with("UuidFromString")) {
            if (!c.arg(1)) return 87;
            if (!c.arg(0)) { m.write(c.arg(1),Uuid{}); return rpc_ok; }
            std::string text;
            for (Va i = 0; i < 37; ++i) {
                const unsigned ch = wide ? m.read<char16_t>(c.arg(0)+2*i) : m.read<std::uint8_t>(c.arg(0)+i);
                if (!ch) break;
                text.push_back(ch < 128 ? char(ch) : '?');
            }
            if (text.size() != 36) return invalid_string;
            auto hex = [](char ch) -> int {
                if (ch >= '0' && ch <= '9') return ch - '0';
                if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
                if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
                return -1;
            };
            // Text order of the sixteen bytes, as positions in the GUID layout.
            constexpr std::array<unsigned,16> order{3,2,1,0,5,4,7,6,8,9,10,11,12,13,14,15};
            Uuid result{};
            for (unsigned i = 0, b = 0; i < 36; ++i) {
                if (i == 8 || i == 13 || i == 18 || i == 23) {
                    if (text[i] != '-') return invalid_string;
                    continue;
                }
                const int hi = hex(text[i]), lo = hex(text[i+1]);
                if (hi < 0 || lo < 0) return invalid_string;
                result[order[b++]] = std::uint8_t(hi*16 + lo);
                ++i;
            }
            m.write(c.arg(1),result);
            return rpc_ok;
        }
    }
    (void)hresult_fail;
    return std::nullopt;
}

} // namespace transmute::win64
