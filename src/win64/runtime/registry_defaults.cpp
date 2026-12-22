#include "win64/runtime/registry_defaults.hpp"

#include <cstdio>
#include <cstring>
#include <random>

namespace transmute::win64 {
namespace {

std::u16string wide(std::string_view text) { return {text.begin(),text.end()}; } // ASCII only

// A random version 4 GUID, so prefixes are told apart like installations.
std::string machine_guid() {
    std::random_device random;
    std::uint32_t v[4];
    for (auto& x : v) x = random();
    char text[37];
    std::snprintf(text,sizeof text,"%08x-%04x-4%03x-%04x-%04x%08x",v[0],v[1] & 0xffff,v[1] >> 20,
                  0x8000 | (v[2] & 0x3fff),v[2] >> 16,v[3]);
    return text;
}

} // namespace

std::vector<RegistryDefault> registry_defaults() {
    std::vector<RegistryDefault> out;
    std::u16string path;
    const auto string = [&](std::string_view name, std::string_view value, std::uint32_t type = 1) {
        const auto text = wide(value);
        std::vector<std::uint8_t> data(text.size()*2+2);
        std::memcpy(data.data(),text.data(),text.size()*2);
        out.push_back({path,wide(name),type,std::move(data)});
    };
    const auto expand = [&](std::string_view name, std::string_view value) { string(name,value,2); };
    const auto number = [&](std::string_view name, std::uint32_t value) {
        std::vector<std::uint8_t> data(4);
        std::memcpy(data.data(),&value,4);
        out.push_back({path,wide(name),4,std::move(data)});
    };

    path = u"hklm\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    string("ProductName","Windows 10 Pro");
    string("EditionID","Professional");
    string("InstallationType","Client");
    string("CurrentVersion","6.3"); // frozen since Windows 8.1
    number("CurrentMajorVersionNumber",10);
    number("CurrentMinorVersionNumber",0);
    string("CurrentBuild","19045");
    string("CurrentBuildNumber","19045");
    string("CurrentType","Multiprocessor Free");
    string("DisplayVersion","22H2");
    string("ReleaseId","2009");
    string("SystemRoot","C:\\Windows");
    path += u"\\Time Zones\\UTC";
    string("Display","(UTC) Coordinated Universal Time");
    string("Std","Coordinated Universal Time");
    string("Dlt","Coordinated Universal Time");
    out.push_back({path,u"TZI",3,std::vector<std::uint8_t>(44)}); // no bias, no daylight saving time

    path = u"hklm\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion";
    string("ProgramFilesDir","C:\\Program Files");
    string("CommonFilesDir","C:\\Program Files\\Common Files");
    expand("ProgramFilesPath","%ProgramFiles%");
    expand("DevicePath","%SystemRoot%\\inf");
    path = u"hklm\\SOFTWARE\\Microsoft\\Cryptography";
    string("MachineGuid",machine_guid());

    path = u"hklm\\SYSTEM\\CurrentControlSet\\Control\\Lsa\\FIPSAlgorithmPolicy";
    number("Enabled",0);

    // The cryptographic service providers of CryptoAPI (capi.cpp).
    constexpr struct { unsigned type; const char* name; const char* label; bool standard; } providers[]{
        {1,"Microsoft Base Cryptographic Provider v1.0","",false},
        {1,"Microsoft Enhanced Cryptographic Provider v1.0","",false},
        {1,"Microsoft Strong Cryptographic Provider","RSA Full (Signature and Key Exchange)",true},
        {3,"Microsoft Base DSS Cryptographic Provider","DSS Signature",true},
        {12,"Microsoft RSA SChannel Cryptographic Provider","RSA SChannel",true},
        {13,"Microsoft Base DSS and Diffie-Hellman Cryptographic Provider","",false},
        {13,"Microsoft Enhanced DSS and Diffie-Hellman Cryptographic Provider","DSS Signature with Diffie-Hellman Key Exchange",true},
        {18,"Microsoft DH SChannel Cryptographic Provider","Diffie-Hellman SChannel",true},
        {24,"Microsoft Enhanced RSA and AES Cryptographic Provider","RSA Full and AES",true}};
    const std::u16string providers_key = u"hklm\\SOFTWARE\\Microsoft\\Cryptography\\Defaults\\";
    for (const auto& p : providers) {
        path = providers_key+u"Provider\\"+wide(p.name);
        number("Type",p.type);
        string("Image Path",p.type%10 == 3 || p.type == 18 ? "%SystemRoot%\\system32\\dssenh.dll" : "%SystemRoot%\\system32\\rsaenh.dll",2);
        if (!p.standard) continue;
        path = providers_key+u"Provider Types\\Type 0"+char16_t(u'0'+p.type/10)+char16_t(u'0'+p.type%10);
        string("Name",p.name);
        string("TypeName",p.label);
    }

    path = u"hklm\\HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\";
    const auto processors = path;
    for (char16_t cpu = u'0'; cpu < u'8'; ++cpu) { // as GetSystemInfo counts them
        path = processors+cpu;
        string("ProcessorNameString","Transmute virtual x64 processor");
        string("Identifier","Intel64 Family 6 Model 0 Stepping 0"); // CPUID leaf 1
        string("VendorIdentifier","GenuineIntel");
        number("~MHz",1000); // the time-stamp counter's rate
    }

    path = u"hklm\\SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment";
    expand("ComSpec","%SystemRoot%\\system32\\cmd.exe");
    expand("Path","%SystemRoot%\\system32;%SystemRoot%");
    string("OS","Windows_NT");
    string("PATHEXT",".COM;.EXE;.BAT;.CMD");
    string("PROCESSOR_ARCHITECTURE","AMD64");
    string("NUMBER_OF_PROCESSORS","8");
    expand("windir","%SystemRoot%");
    path = u"hklm\\SYSTEM\\CurrentControlSet\\Control\\Nls\\CodePage";
    string("ACP","65001");
    string("OEMCP","65001");
    path = u"hklm\\SYSTEM\\CurrentControlSet\\Control\\Nls\\Language";
    string("Default","0409");
    string("InstallLanguage","0409");
    path = u"hklm\\SYSTEM\\CurrentControlSet\\Control\\FileSystem";
    number("LongPathsEnabled",0);
    path = u"hklm\\SYSTEM\\CurrentControlSet\\Control\\ComputerName\\ComputerName";
    string("ComputerName","TRANSMUTE");
    path = u"hklm\\SYSTEM\\CurrentControlSet\\Control\\ComputerName\\ActiveComputerName";
    string("ComputerName","TRANSMUTE");
    path = u"hklm\\SYSTEM\\CurrentControlSet\\Control\\TimeZoneInformation";
    string("TimeZoneKeyName","UTC");
    string("StandardName","Coordinated Universal Time");
    string("DaylightName","Coordinated Universal Time");
    number("Bias",0);
    number("ActiveTimeBias",0);
    path = u"hklm\\SYSTEM\\CurrentControlSet\\Control\\IDConfigDB\\Hardware Profiles\\0001";
    string("HwProfileGuid","{"+machine_guid()+"}");
    string("FriendlyName","Undocked Profile");

    // Folders as SHGetKnownFolderPath reports them.
    constexpr struct { const char* name; const char* path; } folders[]{
        {"AppData","AppData\\Roaming"},{"Local AppData","AppData\\Local"},{"Desktop","Desktop"},
        {"Personal","Documents"},{"My Music","Music"},{"My Pictures","Pictures"},{"My Video","Videos"},
        {"Favorites","Favorites"},{"{374DE290-123F-4565-9164-39C4925E467B}","Downloads"},
        {"Programs","AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs"},
        {"Start Menu","AppData\\Roaming\\Microsoft\\Windows\\Start Menu"},
        {"Startup","AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs\\Startup"},
        {"SendTo","AppData\\Roaming\\Microsoft\\Windows\\SendTo"}};
    const std::u16string explorer = u"hkcu\\Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\";
    path = explorer+u"Shell Folders";
    for (const auto& folder : folders) string(folder.name,std::string("C:\\Users\\Transmute\\")+folder.path);
    path = explorer+u"User Shell Folders";
    for (const auto& folder : folders) expand(folder.name,std::string("%USERPROFILE%\\")+folder.path);
    path = u"hklm\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Shell Folders";
    string("Common AppData","C:\\ProgramData");

    // COM registrations start empty, but their parents always exist.
    for (const auto* root : {u"hkcr",u"hklm\\SOFTWARE\\Classes",u"hkcu\\Software\\Classes"})
        for (const auto* leaf : {u"\\CLSID",u"\\Interface",u"\\TypeLib",u"\\AppID",
                                 u"\\Wow6432Node\\CLSID",u"\\Wow6432Node\\Interface"})
            out.push_back({std::u16string(root)+leaf,{},RegistryDefault::key_only,{}});
    // The two classes of OLEAUT32 that containers look up by name.
    constexpr struct { const char *id, *program, *title; } standard[]{
        {"{0BE35203-8F91-11CE-9DE3-00AA004BB851}","StdFont","Standard Font"},
        {"{0BE35204-8F91-11CE-9DE3-00AA004BB851}","StdPicture","Standard Picture"}};
    for (const auto& type : standard) {
        path = u"hkcr\\"+wide(type.program);
        string("",type.title);
        path += u"\\CLSID";
        string("",type.id);
        path = u"hkcr\\CLSID\\"+wide(type.id);
        string("",type.title);
        path += u"\\ProgID";
        string("",type.program);
    }
    out.push_back({u"hklm\\SOFTWARE\\Wow6432Node\\Microsoft",{},RegistryDefault::key_only,{}});

    path = u"hkcu\\Environment";
    string("TEMP","C:\\Temp");
    string("TMP","C:\\Temp");
    return out;
}

} // namespace transmute::win64
