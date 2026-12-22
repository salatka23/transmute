// Services that need no fixture of their own: blocking Winsock calls that run
// APCs, access control lists by trustee, the owner of the loader lock, console
// screen buffers and a library freed when a pool callback returns.
#include "compat.h"
#pragma clang diagnostic ignored "-Wdeprecated-non-prototype"

typedef unsigned long long Va;
typedef Va (*Function)();
#define CHECK(c) do { if (!(c)) { printf("line %d: error %lu\n",__LINE__,GetLastError()); return 1; } } while (0)
static HMODULE kernel, sockets, security;
#define K(name) ((Function)GetProcAddress(kernel,#name))
#define S(name) ((Function)GetProcAddress(sockets,#name))
#define A(name) ((Function)GetProcAddress(security,#name))

// ---- Winsock ----
static Va client, server;
static volatile LONG apcs;
static void WINAPI apc(Va text) {
    ++apcs;
    if (text == 2) S(send)(client,"later",5,0); // ends the wait from inside it
}
static DWORD WINAPI wake(void* thread) {
    K(Sleep)(50);
    K(QueueUserAPC)(apc,(HANDLE)thread,(Va)1);
    K(Sleep)(50);
    K(QueueUserAPC)(apc,(HANDLE)thread,(Va)2);
    return 0;
}
static int alertable(void) {
    char data[512] = {0};
    CHECK(S(WSAStartup)(0x202,data) == 0);
    struct { unsigned short family, port; unsigned address; char rest[8]; } name = {2,0,0x0100007f,{0}};
    int size = sizeof name;
    const Va listener = S(socket)(2,1,6);
    CHECK((int)S(bind)(listener,&name,size) == 0 && (int)S(listen)(listener,1) == 0 && (int)S(getsockname)(listener,&name,&size) == 0);
    client = S(socket)(2,1,6);
    CHECK((int)S(connect)(client,&name,size) == 0 && (server = S(accept)(listener,(void*)0,(void*)0)) != ~0ull);
    HANDLE self = 0;
    CHECK(K(DuplicateHandle)(~0ull,~0ull-1,~0ull,&self,0,0,2));
    CHECK(CreateThread(0,0,wake,self,0,0));
    CHECK((int)S(recv)(server,data,16,0) == 5 && data[0] == 'l' && apcs == 2);
    return 0;
}

// ---- Access control lists ----
typedef struct { void* multiple; DWORD operation, form, type; const WCHAR* name; } Trustee;
typedef struct { DWORD rights, mode, inheritance; Trustee who; } Entry;
static int lists(void) {
    BYTE authority[6] = {0,0,0,0,0,5}, everyone[16], acl[256];
    void *users, *made, *again;
    DWORD size = sizeof everyone, count = 9;
    CHECK(A(AllocateAndInitializeSid)(authority,2,32,545,0,0,0,0,0,0,&users) && A(CreateWellKnownSid)(1,(void*)0,everyone,&size));
    CHECK(A(InitializeAcl)(acl,256,2) && A(AddAccessDeniedAce)(acl,2,4,everyone) && A(AddAccessAllowedAce)(acl,2,1,users));

    // A new grant comes after what the list denies first and before the rest.
    Entry entry, *entries;
    A(BuildExplicitAccessWithNameW)(&entry,L"CURRENT_USER",2,1,3);
    CHECK(entry.rights == 2 && entry.mode == 1 && entry.inheritance == 3 && entry.who.form == 1 && !entry.who.multiple && !entry.who.type);
    CHECK(A(SetEntriesInAclW)(1,&entry,acl,&made) == 0 && A(GetExplicitEntriesFromAclW)(made,&count,&entries) == 0 && count == 3);
    CHECK(entries[0].mode == 3 && entries[0].rights == 4 && A(EqualSid)(entries[0].who.name,everyone));
    CHECK(entries[1].mode == 1 && entries[1].rights == 2 && entries[1].inheritance == 3 && entries[1].who.form == 0);
    CHECK(entries[2].mode == 1 && A(EqualSid)(entries[2].who.name,users));

    // Revoking takes what was granted and leaves what is denied.
    CHECK(A(AddAccessAllowedAce)(acl,2,1,everyone));
    entry = (Entry){0,4,0,{0,0,0,0,(const WCHAR*)everyone}};
    CHECK(A(SetEntriesInAclW)(1,&entry,acl,&again) == 0 && A(GetExplicitEntriesFromAclW)(again,&count,&entries) == 0);
    CHECK(count == 2 && entries[0].mode == 3 && A(EqualSid)(entries[1].who.name,users));

    BYTE* descriptor = 0;
    Trustee owner = {0,0,0,0,(const WCHAR*)users};
    int present = 0, defaulted = 0;
    void* list = 0;
    entry = (Entry){7,1,0,owner};
    CHECK(A(BuildSecurityDescriptorW)(&owner,(void*)0,1,&entry,0,(void*)0,(void*)0,&size,&descriptor) == 0);
    CHECK(A(GetSecurityDescriptorLength)(descriptor) == size && A(GetSecurityDescriptorOwner)(descriptor,&list,&defaulted) && A(EqualSid)(list,users));
    CHECK(A(GetSecurityDescriptorDacl)(descriptor,&present,&list,&defaulted) && present);
    CHECK(A(GetExplicitEntriesFromAclW)(list,&count,&entries) == 0 && count == 1 && entries[0].rights == 7);

    void *first, *second;
    int equal = 9;
    CHECK(A(AllocateAndInitializeSid)(authority,5,21,1,2,3,500,0,0,0,&first) && A(AllocateAndInitializeSid)(authority,5,21,1,2,3,501,0,0,0,&second));
    CHECK(A(EqualDomainSid)(first,second,&equal) && equal == 1 && A(EqualDomainSid)(first,users,&equal) && equal == 0);
    CHECK(!A(EqualDomainSid)(first,everyone,&equal) && GetLastError() == 1258);
    BYTE domain[24];
    size = 4;
    CHECK(!A(GetWindowsAccountDomainSid)(first,domain,&size) && GetLastError() == 122 && size == 24);
    CHECK(A(GetWindowsAccountDomainSid)(first,domain,&size) && domain[1] == 4 && domain[20] == 3);
    return 0;
}

// ---- The loader lock ----
static Va block(void) { Va value; __asm__("movq %%gs:0x60, %0" : "=r"(value)); return value; }
static int loader_lock(void) {
    const Va* section = *(Va**)(block()+0x110);
    CHECK(section && section[2] == 0 && (int)section[1] == -1); // nobody owns it here
    return 0;
}

// ---- Console screen buffers ----
static int screens(void) {
    CHECK(K(AllocConsole)());
    const Va screen = K(CreateConsoleScreenBuffer)(0xc0000000,3,(void*)0,1,(void*)0);
    CHECK(screen != ~0ull);
    DWORD written = 0;
    char text[8] = {0};
    CHECK(K(WriteConsoleOutputCharacterA)(screen,"hello",5,0x00010002,&written) && written == 5);
    CHECK(K(ReadConsoleOutputCharacterA)(screen,text,5,0x00010002,&written) && written == 5 && text[0] == 'h' && text[4] == 'o');
    struct { short width, height, x, y; unsigned short attributes; short left, top, right, bottom, most_x, most_y; } info;
    CHECK(K(SetConsoleCursorPosition)(screen,0x00020003) && K(GetConsoleScreenBufferInfo)(screen,&info) && info.x == 3 && info.y == 2);
    CHECK(K(SetConsoleScreenBufferSize)(screen,0x00640064) && K(GetConsoleScreenBufferInfo)(screen,&info) && info.width == 100 && info.height == 100);
    CHECK(CloseHandle((HANDLE)screen) && K(FreeConsole)());
    return 0;
}

// ---- Thread pool ----
static HANDLE finished;
static void WINAPI work(Va instance, void* library) {
    K(FreeLibraryWhenCallbackReturns)(instance,library);
    K(SetEventWhenCallbackReturns)(instance,finished);
}
static int unload(void) {
    HMODULE library = LoadLibraryA("fxcorpus_dll.dll");
    CHECK(library && (finished = (HANDLE)K(CreateEventA)((void*)0,0,0,(void*)0)));
    CHECK(K(TrySubmitThreadpoolCallback)(work,library,(void*)0) && WaitForSingleObject(finished,10000) == 0);
    for (int i = 0; i < 200 && GetModuleHandleA("fxcorpus_dll.dll"); ++i) K(Sleep)(10);
    CHECK(!GetModuleHandleA("fxcorpus_dll.dll"));
    return 0;
}

// ---- Language groups ----
static int groups, found;
static int WINAPI group_name(DWORD group, const WCHAR* number, const WCHAR* name, DWORD flags, Va parameter) {
    if (group == (DWORD)++groups && number[0] && name[0] && flags == 1 && parameter == 7) return 1;
    groups = -100;
    return 0;
}
static int WINAPI group_locale(DWORD group, DWORD locale, const char* number, Va parameter) {
    if (group != 5 || parameter != 9 || number[0] != '0' || !K(IsValidLocale)(locale,2)) found = -1000;
    if (locale == 0x402) found |= 1; // Bulgarian
    if (locale == 0x419) found |= 2; // Russian
    if (locale == 0x409 || locale == 0x408) found |= 4;
    return 1;
}
static int language_groups(void) {
    CHECK(K(EnumSystemLanguageGroupsW)(group_name,0,(Va)7) && groups == 17);
    CHECK(K(EnumLanguageGroupLocalesA)(group_locale,5,0,(Va)9) && found == 3);
    CHECK((int)K(IsValidLanguageGroup)(17,1) == 1 && !(int)K(IsValidLanguageGroup)(18,1) && !(int)K(IsValidLanguageGroup)(0,2));
    CHECK(!(int)K(EnumLanguageGroupLocalesA)(group_locale,18,0,(Va)9) && GetLastError() == 87);
    CHECK(!(int)K(EnumSystemLanguageGroupsA)(group_name,3,(Va)7) && GetLastError() == 1004);
    return 0;
}

int main(void) {
    kernel = GetModuleHandleA("kernel32.dll");
    sockets = LoadLibraryA("ws2_32.dll");
    security = LoadLibraryA("advapi32.dll");
    if (alertable() || lists() || loader_lock() || screens() || unload() || language_groups()) return 1;
    printf("late services ok\n");
    return 0;
}
