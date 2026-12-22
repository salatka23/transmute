// SIDs, ACLs, security descriptors, SDDL and account lookup as documented
// on Microsoft Learn and in [MS-DTYP].
#include "api.h"

IMPORT int CopySid(u32,void*,void*);
IMPORT int IsWellKnownSid(void*,int);
IMPORT int CreateWellKnownSid(int,void*,void*,u32*);
IMPORT u32 GetLengthSid(void*);
IMPORT int EqualSid(void*,void*);
IMPORT int ConvertSidToStringSidW(void*,u16**);
IMPORT int ConvertStringSidToSidW(const u16*,void**);
IMPORT int LookupAccountSidW(const u16*,void*,u16*,u32*,u16*,u32*,u32*);
IMPORT int LookupAccountNameW(const u16*,const u16*,void*,u32*,u16*,u32*,u32*);
IMPORT int InitializeAcl(void*,u32,u32);
IMPORT int AddAccessAllowedAce(void*,u32,u32,void*);
IMPORT int AddAccessDeniedAceEx(void*,u32,u32,u32,void*);
IMPORT int GetAclInformation(void*,void*,u32,int);
IMPORT int GetAce(void*,u32,void**);
IMPORT int DeleteAce(void*,u32);
IMPORT u32 SetEntriesInAclW(u32,void*,void*,void**);
IMPORT int InitializeSecurityDescriptor(void*,u32);
IMPORT int SetSecurityDescriptorOwner(void*,void*,int);
IMPORT int GetSecurityDescriptorOwner(void*,void**,int*);
IMPORT int SetSecurityDescriptorDacl(void*,int,void*,int);
IMPORT u32 GetSecurityDescriptorLength(void*);
IMPORT int MakeSelfRelativeSD(void*,void*,u32*);
IMPORT u32 GetNamedSecurityInfoW(const u16*,int,u32,void**,void**,void**,void**,void**);
IMPORT u32 SetNamedSecurityInfoW(const u16*,int,u32,void*,void*,void*,void*);
IMPORT int GetFileSecurityW(const u16*,u32,void*,u32,u32*);
IMPORT int ConvertStringSecurityDescriptorToSecurityDescriptorW(const u16*,u32,void**,u32*);
IMPORT int ConvertSecurityDescriptorToStringSecurityDescriptorW(void*,u32,u32,u16**,u32*);
IMPORT int OpenProcessToken(handle,u32,handle*);
IMPORT int GetTokenInformation(handle,int,void*,u32,u32*);
IMPORT int CloseHandle(handle);
IMPORT void* LocalFree(void*);
IMPORT handle CreateFileW(const u16*,u32,u32,void*,u32,u32,handle);

static int same(const u16* a, const u16* b) {
    for (; *a && *a == *b; ++a, ++b) {}
    return *a == *b;
}

static int sids(void) {
    u8 world[16], copy[16];
    u32 size = sizeof world;
    if (!CreateWellKnownSid(1, 0, world, &size) || size != 12 || !IsWellKnownSid(world, 1)) return 1;
    if (CopySid(4, copy, world) || GetLastError() != 122) return 2;
    if (!CopySid(sizeof copy, copy, world) || !EqualSid(copy, world)) return 3;
    u16* text = 0;
    if (!ConvertSidToStringSidW(world, &text) || !same(text, W("S-1-1-0"))) return 4;
    LocalFree(text);
    void* admins = 0;
    if (!ConvertStringSidToSidW(W("BA"), &admins) || !IsWellKnownSid(admins, 26)) return 5;
    if (!ConvertSidToStringSidW(admins, &text) || !same(text, W("S-1-5-32-544"))) return 6;
    LocalFree(text);
    u16 name[32], domain[32];
    u32 name_size = 32, domain_size = 32, use = 0;
    if (!LookupAccountSidW(0, admins, name, &name_size, domain, &domain_size, &use) ||
        !same(name, W("Administrators")) || !same(domain, W("BUILTIN")) || use != 4 || name_size != 14) return 7;
    LocalFree(admins);
    void* bad = 0;
    if (ConvertStringSidToSidW(W("S-1-x"), &bad) || GetLastError() != 1337) return 8;
    // The process token's user resolves to the same account by name.
    handle token = 0;
    u8 info[256];
    u32 needed = 0;
    if (!OpenProcessToken(GetCurrentProcess(), 8, &token)) return 9;
    if (GetTokenInformation(token, 1, info, 8, &needed) || GetLastError() != 122 || needed < 16+12) return 10;
    if (!GetTokenInformation(token, 1, info, sizeof info, &needed)) return 11;
    void* user = *(void**)info;
    name_size = 32; domain_size = 32;
    if (!LookupAccountSidW(0, user, name, &name_size, domain, &domain_size, &use) || use != 1) return 12;
    u8 found[68];
    u32 found_size = sizeof found;
    domain_size = 32;
    if (!LookupAccountNameW(0, name, found, &found_size, domain, &domain_size, &use) ||
        !EqualSid(found, user) || use != 1) return 13;
    name_size = 2; domain_size = 32;
    if (LookupAccountSidW(0, user, name, &name_size, domain, &domain_size, &use) ||
        GetLastError() != 122 || name_size != 10) return 14;
    if (!GetTokenInformation(token, 2, info, sizeof info, &needed) || *(u32*)info < 2) return 15;
    CloseHandle(token);
    return 0;
}

static int acls(void) {
    u8 acl[128], world[12], system[12];
    u32 size = 12;
    CreateWellKnownSid(1, 0, world, &size);
    size = 12;
    CreateWellKnownSid(22, 0, system, &size);
    if (!InitializeAcl(acl, sizeof acl, 2)) return 20;
    if (!AddAccessAllowedAce(acl, 2, 0x120089, world) || !AddAccessDeniedAceEx(acl, 2, 3, 0x40000, system)) return 21;
    u32 sizes[3];
    if (!GetAclInformation(acl, sizes, sizeof sizes, 2) || sizes[0] != 2 || sizes[1] != 8+20+20 ||
        sizes[2] != 128-48) return 22;
    u8* ace = 0;
    if (!GetAce(acl, 1, (void**)&ace) || ace[0] != 1 || ace[1] != 3 || *(u32*)(ace+4) != 0x40000 ||
        !EqualSid(ace+8, system)) return 23;
    if (!DeleteAce(acl, 0) || !GetAce(acl, 0, (void**)&ace) || ace[0] != 1) return 24;
    if (GetAce(acl, 1, (void**)&ace) || GetLastError() != 87) return 25;
    u8 small[16];
    if (!InitializeAcl(small, sizeof small, 2) || AddAccessAllowedAce(small, 2, 1, world) ||
        GetLastError() != 1344) return 26;
    // EXPLICIT_ACCESS_W: grant Everyone read and revoke SYSTEM, which
    // leaves what SYSTEM is denied. The denial stays first.
    u64 entries[12] = {0};
    u32* e = (u32*)entries;
    e[0] = 0x120089; e[1] = 1; e[2] = 3; e[7] = 0; entries[5] = (u64)world;
    e[12] = 0; e[13] = 4; entries[11] = (u64)system;
    void* result = 0;
    if (SetEntriesInAclW(2, entries, acl, &result) || !result) return 27;
    if (!GetAclInformation(result, sizes, sizeof sizes, 2) || sizes[0] != 2) return 28;
    if (!GetAce(result, 0, (void**)&ace) || ace[0] != 1 || !EqualSid(ace+8, system)) return 29;
    if (!GetAce(result, 1, (void**)&ace) || ace[0] != 0 || ace[1] != 3 || !EqualSid(ace+8, world)) return 29;
    LocalFree(result);
    return 0;
}

static int descriptors(void) {
    u8 absolute[40], relative[128], world[12];
    u32 size = 12;
    CreateWellKnownSid(1, 0, world, &size);
    if (!InitializeSecurityDescriptor(absolute, 1) || !SetSecurityDescriptorOwner(absolute, world, 0) ||
        !SetSecurityDescriptorDacl(absolute, 1, 0, 0)) return 40;
    u32 length = 4;
    if (MakeSelfRelativeSD(absolute, relative, &length) || GetLastError() != 122 || length != 20+12) return 41;
    if (!MakeSelfRelativeSD(absolute, relative, &length) || GetSecurityDescriptorLength(relative) != 32) return 42;
    void* owner = 0;
    int defaulted = 1;
    if (!GetSecurityDescriptorOwner(relative, &owner, &defaulted) || defaulted ||
        owner != relative+20 || !EqualSid(owner, world)) return 43;
    void* sd = 0;
    u32 sd_size = 0;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            W("O:BAG:SYD:P(A;OICI;FA;;;SY)(A;OICI;0x1200a9;;;WD)"), 1, &sd, &sd_size) || !sd) return 44;
    if (GetSecurityDescriptorLength(sd) != sd_size) return 45;
    u16* text = 0;
    if (!ConvertSecurityDescriptorToStringSecurityDescriptorW(sd, 1, 7, &text, 0) ||
        !same(text, W("O:BAG:SYD:P(A;OICI;FA;;;SY)(A;OICI;0x1200A9;;;WD)"))) return 46;
    LocalFree(text);
    // Files report the guest user as owner; a stored DACL is read back.
    handle file = CreateFileW(W("C:\\secured.txt"), 0x40000000, 0, 0, 2, 0x80, 0);
    if (file == (handle)-1) return 47;
    CloseHandle(file);
    void *file_owner = 0, *dacl = 0, *descriptor = 0;
    if (GetNamedSecurityInfoW(W("C:\\secured.txt"), 1, 5, &file_owner, 0, &dacl, 0, &descriptor) ||
        !file_owner || !dacl || !descriptor) return 48;
    u16 name[32], domain[32];
    u32 name_size = 32, domain_size = 32, use = 0;
    if (!LookupAccountSidW(0, file_owner, name, &name_size, domain, &domain_size, &use) || use != 1) return 49;
    LocalFree(descriptor);
    int present = 0;
    void* new_dacl = 0;
    if (!*(u8*)sd) return 50;
    // Self-relative SD from SDDL: DACL at the offset in the header.
    new_dacl = (u8*)sd + *(u32*)((u8*)sd+16);
    (void)present;
    if (SetNamedSecurityInfoW(W("C:\\secured.txt"), 1, 4, 0, 0, new_dacl, 0)) return 51;
    u32 needed = 0;
    u8 buffer[256];
    if (GetFileSecurityW(W("C:\\secured.txt"), 4, buffer, 8, &needed) || GetLastError() != 122) return 52;
    if (!GetFileSecurityW(W("C:\\secured.txt"), 4, buffer, sizeof buffer, &needed)) return 53;
    if (!ConvertSecurityDescriptorToStringSecurityDescriptorW(buffer, 1, 4, &text, 0) ||
        !same(text, W("D:(A;OICI;FA;;;SY)(A;OICI;0x1200A9;;;WD)"))) return 54;
    LocalFree(text);
    if (GetNamedSecurityInfoW(W("C:\\missing.txt"), 1, 4, 0, 0, &dacl, 0, &descriptor) != 2) return 55;
    if (GetNamedSecurityInfoW(W("C:\\secured.txt"), 1, 8, 0, 0, 0, 0, &descriptor) != 1314) return 56;
    LocalFree(sd);
    return 0;
}

int entry(void) {
    int code = sids();
    if (!code) code = acls();
    if (!code) code = descriptors();
    if (code) ExitProcess(code);
    PRINT("security identifiers, ACLs and descriptors OK\n");
    return 0;
}
