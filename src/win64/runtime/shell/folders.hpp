#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace transmute::win64::shell_folders {

using Guid = std::array<std::uint8_t,16>;
inline constexpr unsigned none = 0x100; // outside the low byte reserved for CSIDL
inline constexpr std::u16string_view current_user = u"C:\\Users\\Transmute";
inline constexpr std::u16string_view default_user = u"C:\\Users\\Default";

struct Location {
    Guid key{};
    unsigned csidl;
    const char16_t* path;

    // GUID Data1, Data2 and Data3 are little-endian. Data4 is a byte array.
    consteval Location(const char (&id)[37],unsigned number,const char16_t* text)
        : csidl(number), path(text) {
        constexpr unsigned order[]{3,2,1,0,5,4,7,6,8,9,10,11,12,13,14,15};
        auto hex=[](char ch) -> unsigned {
            if (ch>='0' && ch<='9') return ch-'0';
            if (ch>='A' && ch<='F') return ch-'A'+10;
            throw "invalid known folder identifier";
        };
        unsigned i=0;
        for (auto index : order) {
            if (i==8 || i==13 || i==18 || i==23) {
                if (id[i++]!='-') throw "invalid known folder separator";
            }
            key[index]=static_cast<std::uint8_t>(16*hex(id[i])+hex(id[i+1]));
            i+=2;
        }
    }

    std::u16string resolve(std::u16string_view profile) const {
        if (!path) return {};
        const std::u16string_view suffix(path);
        if (suffix.starts_with(u"C:\\")) return std::u16string(suffix);
        std::u16string result(profile);
        if (!suffix.empty()) result.append(u"\\").append(suffix);
        return result;
    }
};

// Public identifiers and default locations from Microsoft Learn
// https://learn.microsoft.com/windows/win32/shell/knownfolderid
// Keep the GUID and legacy CSIDL on the same row so PIDLs and both path
// APIs agree. These are guest names only, independent of Darwin and HOME.
inline constexpr Location locations[]{
    // Relative paths start at the selected guest profile.
    {"5E6C858F-0E22-4760-9AFE-EA3317B67173", 0x28, u""}, // Profile
    {"B4BFCC3A-DB2C-424C-B029-7FE99A87C641", 0x00, u"Desktop"},
    {"FDD39AD0-238F-46AF-ADB4-6C85480369C7", 0x05, u"Documents"},
    {"1777F761-68AD-4D8A-87BD-30B759FA33DD", 0x06, u"Favorites"},
    {"4BD8D571-6D19-48D3-BE97-422220080E43", 0x0d, u"Music"},
    {"18989B1D-99B5-455B-841C-AB7C74E4DDFC", 0x0e, u"Videos"},
    {"33E28130-4E1E-4676-835A-98395C3BC3BB", 0x27, u"Pictures"},
    {"374DE290-123F-4565-9164-39C4925E467B", none, u"Downloads"},
    {"56784854-C6CB-462B-8169-88E350ACB882", none, u"Contacts"},
    {"BFB9D5E0-C6A9-404C-B2B2-AE6DB6AF4968", none, u"Links"},
    {"31C0DD25-9439-4F12-BF41-7FF4EDA38722", none, u"3D Objects"},
    {"4C5C32FF-BB9D-43B0-B5B4-2D72E54EAAA4", none, u"Saved Games"},
    {"7D1D3A04-DEBB-4115-95CF-2F29DA2920DA", none, u"Searches"},
    {"AB5FB87B-7CE2-4F83-915D-550846C9537B", none, uR"(Pictures\Camera Roll)"},
    {"3B193882-D3AD-4EAB-965A-69829D1FB59F", none, uR"(Pictures\Saved Pictures)"},
    {"B7BEDE81-DF94-4682-A7D8-57A52620B86F", none, uR"(Pictures\Screenshots)"},
    {"69D2CF90-FC33-4FB7-9A0C-EBB0F0FCB43C", none, uR"(Pictures\Slide Shows)"},
    {"DE92C1C7-837F-4F69-A3BB-86E631204A23", none, uR"(Music\Playlists)"},
    {"A52BBA46-E9E1-435F-B3D9-28DAA648C0F6", none, u"OneDrive"},
    {"24D89E24-2F19-4534-9DDE-6A6671FBB8FE", none, uR"(OneDrive\Documents)"},
    {"339719B5-8C47-4894-94C2-D8F77ADD44A6", none, uR"(OneDrive\Pictures)"},
    {"767E6811-49CB-4273-87C2-20F355E1085B", none, uR"(OneDrive\Pictures\Camera Roll)"},

    // Application data and per-user shell directories.
    {"F1B32785-6FBA-4FCF-9D55-7B8E7F157091", 0x1c, uR"(AppData\Local)"},
    {"A520A1A4-1780-4FF6-BD18-167343C5AF16", none, uR"(AppData\LocalLow)"},
    {"3EB685DB-65F9-4CF6-A03A-E3EF65729F3D", 0x1a, uR"(AppData\Roaming)"},
    {"5CD7AEE2-2219-4A67-B85D-6C9CE15660CB", none, uR"(AppData\Local\Programs)"},
    {"BCBD3057-CA5C-4622-B42D-BC56DB0AE516", none, uR"(AppData\Local\Programs\Common)"},
    {"625B53C3-AB48-4EC1-BA1F-A1EF4146FC19", 0x0b, uR"(AppData\Roaming\Microsoft\Windows\Start Menu)"},
    {"A77F5D77-2E2B-44C3-A6A2-ABA601054A51", 0x02, uR"(AppData\Roaming\Microsoft\Windows\Start Menu\Programs)"},
    {"B97D20BB-F46A-4C97-BA10-5E3608430854", 0x07, uR"(AppData\Roaming\Microsoft\Windows\Start Menu\Programs\Startup)"},
    {"724EF170-A42D-4FEF-9F26-B60E846FBA4F", 0x30, uR"(AppData\Roaming\Microsoft\Windows\Start Menu\Programs\Administrative Tools)"},
    {"AE50C081-EBD2-438A-8655-8A092E34987A", 0x08, uR"(AppData\Roaming\Microsoft\Windows\Recent)"},
    {"8983036C-27C0-404B-8F08-102D10DCFD74", 0x09, uR"(AppData\Roaming\Microsoft\Windows\SendTo)"},
    {"A63293E8-664E-48DB-A079-DF759E0509F7", 0x15, uR"(AppData\Roaming\Microsoft\Windows\Templates)"},
    {"C5ABBF53-E17F-4121-8900-86626FC2C973", 0x13, uR"(AppData\Roaming\Microsoft\Windows\Network Shortcuts)"},
    {"9274BD8D-CFD1-41C3-B35E-B13F55A758F4", 0x1b, uR"(AppData\Roaming\Microsoft\Windows\Printer Shortcuts)"},
    {"2B0F765D-C0E9-4171-908E-08A611B84FF6", 0x21, uR"(AppData\Roaming\Microsoft\Windows\Cookies)"},
    {"D9DC8A3B-B784-432E-A781-5A1130A75963", 0x22, uR"(AppData\Local\Microsoft\Windows\History)"},
    {"352481E8-33BE-4251-BA85-6007CAEDCF9D", 0x20, uR"(AppData\Local\Microsoft\Windows\Temporary Internet Files)"},
    {"9E52AB10-F80D-49DF-ACB8-4330F5687855", 0x3b, uR"(AppData\Local\Microsoft\Windows\Burn\Burn)"},
    {"1B3EA5DC-B587-4786-B4EF-BD1DC332AEAE", none, uR"(AppData\Roaming\Microsoft\Windows\Libraries)"},
    {"52A4F021-7B75-48A9-9F6B-4B87A210BC8F", none, uR"(AppData\Roaming\Microsoft\Internet Explorer\Quick Launch)"},
    {"9E3995AB-1F9C-4F13-B827-48B24B6C7174", none, uR"(AppData\Roaming\Microsoft\Internet Explorer\Quick Launch\User Pinned)"},
    {"008CA0B1-55B4-4C56-B8A8-4DE4B299D3BE", none, uR"(AppData\Roaming\Microsoft\Windows\AccountPictures)"},
    {"A3918781-E5F2-4890-B3D9-A7E54332328C", none, uR"(AppData\Local\Microsoft\Windows\Application Shortcuts)"},
    {"B2C5E279-7ADD-439F-B28C-C41FE1BBF672", none, uR"(AppData\Local\Desktop)"},
    {"7BE16610-1F7F-44AC-BFF0-83E15F2FFCA1", none, uR"(AppData\Local\Documents)"},
    {"7CFBEFBC-DE1F-45AA-B843-A542AC536CC9", none, uR"(AppData\Local\Favorites)"},
    {"559D40A3-A036-40FA-AF61-84CB430A4D34", none, uR"(AppData\Local\ProgramData)"},

    // Absolute paths are independent of the user and follow the AMD64 layout.
    {"F38BF404-1D43-42F2-9305-67DE0B28FC23", 0x24, uR"(C:\Windows)"},
    {"1AC14E77-02E7-4E5D-B744-2EB1AE5198B7", 0x25, uR"(C:\Windows\System32)"},
    {"D65231B0-B2F1-4857-A4CE-A8E7C6EA7D27", 0x29, uR"(C:\Windows\SysWOW64)"},
    {"FD228CB7-AE11-4AE3-864C-16F3910AB8FE", 0x14, uR"(C:\Windows\Fonts)"},
    {"8AD10C31-2ADB-4296-A8F7-E4701232C972", 0x38, uR"(C:\Windows\Resources)"},
    {"2A00375E-224C-49DE-B8D1-440DF7EF3DDC", 0x39, uR"(C:\Windows\Resources\0409)"},
    {"905E63B6-C1BF-494E-B29C-65B732D3D21A", 0x26, uR"(C:\Program Files)"},
    {"6D809377-6AF0-444B-8957-A3773F02200E", none, uR"(C:\Program Files)"}, // ProgramFilesX64
    {"7C5A40EF-A0FB-4BFC-874A-C0F2E0B9FA8E", 0x2a, uR"(C:\Program Files (x86))"},
    {"F7F1ED05-9F6D-47A2-AAAE-29D317C6F066", 0x2b, uR"(C:\Program Files\Common Files)"},
    {"6365D5A7-0F0D-45E5-87F6-0DA56B6A4F7D", none, uR"(C:\Program Files\Common Files)"}, // ProgramFilesCommonX64
    {"DE974D24-D9C6-4D3E-BF91-F4455120B917", 0x2c, uR"(C:\Program Files (x86)\Common Files)"},
    {"62AB5D82-FDC1-4DC3-A9DD-070D1D495D97", 0x23, uR"(C:\ProgramData)"},
    {"A4115719-D62E-491D-AA7C-E74B8BE3B067", 0x16, uR"(C:\ProgramData\Microsoft\Windows\Start Menu)"},
    {"0139D44E-6AFE-49F2-8690-3DAFCAE6FFB8", 0x17, uR"(C:\ProgramData\Microsoft\Windows\Start Menu\Programs)"},
    {"82A5EA35-D9CD-47C5-9629-E15D2F714E6E", 0x18, uR"(C:\ProgramData\Microsoft\Windows\Start Menu\Programs\Startup)"},
    {"B94237E7-57AC-4347-9151-B08C6C32D1F7", 0x2d, uR"(C:\ProgramData\Microsoft\Windows\Templates)"},
    {"D0384E7D-BAC3-4797-8F14-CBA229B392B5", 0x2f, uR"(C:\ProgramData\Microsoft\Windows\Start Menu\Programs\Administrative Tools)"},
    {"C1BAE2D0-10DF-4334-BEDD-7AA20B227A9D", 0x3a, uR"(C:\ProgramData\OEM Links)"},
    {"48DAF80B-E6CF-4F4E-B800-0E69D84EE384", none, uR"(C:\ProgramData\Microsoft\Windows\Libraries)"},
    {"0762D272-C50A-4BB0-A382-697DCD729B80", none, uR"(C:\Users)"},
    {"DFDF76A2-C82A-4D63-906A-5644AC457385", none, uR"(C:\Users\Public)"},
    {"C4AA340D-F20F-4863-AFEF-F87EF2E6BA25", 0x19, uR"(C:\Users\Public\Desktop)"},
    {"ED4824AF-DCE4-45A8-81E2-FC7965083634", 0x2e, uR"(C:\Users\Public\Documents)"},
    {"3D644C9B-1FB8-4F30-9B45-F670235F79C0", none, uR"(C:\Users\Public\Downloads)"},
    {"3214FAB5-9757-4298-BB61-92A9DEAA44FF", 0x35, uR"(C:\Users\Public\Music)"},
    {"B6EBFB86-6907-413C-9AF7-4FC2ABF07CC5", 0x36, uR"(C:\Users\Public\Pictures)"},
    {"2400183A-6185-49FB-A2D8-4A392A602BA3", 0x37, uR"(C:\Users\Public\Videos)"},
    {"0482AF6C-08F1-4C34-8C90-E17EC98B1E17", none, uR"(C:\Users\Public\AccountPictures)"},

    // These shell namespace objects have no filesystem path.
    {"0AC0837C-BBF8-452A-850D-79D08E667CA7", none, nullptr}, // ComputerFolder
    {"D20BEEC4-5CA8-4905-AE3B-BF251EA09B53", none, nullptr}, // NetworkFolder
    {"82A74AEB-AEB4-465C-A014-D097EE346D63", none, nullptr}, // ControlPanelFolder
    {"B7534046-3ECB-4C18-BE4E-64CD4CB7D6AC", none, nullptr}, // RecycleBinFolder
    {"76FC4E2D-D6AD-4519-A663-37BD56068185", none, nullptr}, // PrintersFolder
    {"6F0CD92B-2E97-45D1-88FF-B0D186B8DEDD", none, nullptr}, // ConnectionsFolder
    {"4D9F7874-4E0C-4904-967B-40B0D20C3E4B", none, nullptr}, // InternetFolder
    {"1E87508D-89C2-42F0-8A7E-645A0F50CA58", none, nullptr}, // AppsFolder
    {"F3CE0F7C-4901-4ACC-8648-D5D44B04EF8F", none, nullptr}, // UsersFiles
    {"A302545D-DEFF-464B-ABE8-61C8648D939B", none, nullptr}, // UsersLibraries
    {"190337D1-B8CA-4121-A639-6D472D16972A", none, nullptr}, // SearchHome
    {"EE32E446-31CA-4ABA-814F-A5EBD2FD6D5E", none, nullptr}, // SEARCH_CSC
    {"98EC0E18-2098-4D44-8644-66979315A281", none, nullptr}, // SEARCH_MAPI
    {"DE61D971-5EBC-4F02-A3A9-6C82895E5C04", none, nullptr}, // AddNewPrograms
    {"DF7266AC-9274-4867-8D55-3BD661DE872D", none, nullptr}, // ChangeRemovePrograms
    {"A305CE99-F527-492B-8B1A-7E76FA98D6E4", none, nullptr}, // AppUpdates
    {"4BFEFB45-347D-4006-A5BE-AC0CB0567192", none, nullptr}, // ConflictFolder
    {"43668BF8-C14E-49B2-97C9-747784D784B7", none, nullptr}, // SyncManagerFolder
    {"289A9A43-BE44-4057-A41B-587A76D7E7F9", none, nullptr}, // SyncResultsFolder
    {"0F214138-B1D3-4A90-BBA9-27CBC0C5389A", none, nullptr}, // SyncSetupFolder
};

inline const Location* lookup(const Guid& key) {
    auto entry=std::ranges::find(locations,key,&Location::key);
    return entry==std::end(locations) ? nullptr : entry;
}

inline std::u16string legacy(unsigned flags,std::u16string_view profile=current_user) {
    auto id=flags&0xff;
    if (id==0x10) id=0; // CSIDL_DESKTOPDIRECTORY and CSIDL_DESKTOP share a path
    auto entry=std::ranges::find(locations,id,&Location::csidl);
    return entry==std::end(locations) ? std::u16string{} : entry->resolve(profile);
}

} // namespace transmute::win64::shell_folders
