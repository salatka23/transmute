// Text in the code pages of Windows, and what a short buffer receives. ATL's
// string classes measure with the terminator, convert into a buffer without
// room for it and ignore the error.
#include "compat.h"
#pragma clang diagnostic ignored "-Wdeprecated-non-prototype"

typedef unsigned long long Va;
typedef Va (*Function)();
#define K(name) ((Function)GetProcAddress(kernel,#name))
#define NONE ((void*)0)
static HMODULE kernel;

static void wide(unsigned page, DWORD flags, const char* text, int length, int room) {
    WCHAR out[16];
    for (int i = 0; i < 16; ++i) out[i] = 0x2a;
    SetLastError(0);
    const int n = (int)K(MultiByteToWideChar)((Va)page,(Va)flags,text,(Va)length,out,(Va)room);
    const DWORD error = GetLastError();
    printf("%u to wide: %d error %lu:",page,n,error);
    for (int i = 0; i < 6; ++i) printf(" %x",out[i]);
    printf("\n");
}
static void narrow(unsigned page, DWORD flags, const WCHAR* text, int length, int room, const char* unknown) {
    unsigned char out[16];
    int used = 7;
    for (int i = 0; i < 16; ++i) out[i] = 0x2a;
    SetLastError(0);
    const int n = (int)K(WideCharToMultiByte)((Va)page,(Va)flags,text,(Va)length,out,(Va)room,unknown,&used);
    const DWORD error = GetLastError();
    printf("%u from wide: %d error %lu, unknown %d:",page,n,error,used);
    for (int i = 0; i < 6; ++i) printf(" %x",out[i]);
    printf("\n");
}

int main(void) {
    static const WCHAR greek[] = {0x3b1,0x3b2,0}, russian[] = {0x43f,0x440,'!',0}, japanese[] = {0x65e5,0x672c,0},
        accents[] = {0xe4,0x20ac,0x1e01,0};
    unsigned char info[20];
    kernel = LoadLibraryA("kernel32.dll");
    // Short buffers.
    wide(65001,0,"abcdef",-1,6);
    wide(3,0,"abc",-1,2);
    narrow(65001,0,japanese,-1,4,NONE);
    narrow(932,0,japanese,-1,3,NONE);
    // One byte a character.
    wide(1251,0,"\xef\xf0!",-1,16);
    narrow(1251,0,russian,-1,16,NONE);
    narrow(1253,0,greek,-1,16,NONE);
    narrow(1252,0,russian,-1,16,"#");
    narrow(1251,0,accents,3,16,NONE);
    narrow(1251,0x400,accents,3,16,NONE);
    wide(866,0,"\xaf\xe0",-1,16);
    wide(1252,8,"\x90\x80",-1,16);
    wide(1253,8,"\xaa",-1,16);
    wide(1253,0,"\xaa",-1,16);
    // Two bytes a character.
    wide(932,0,"\x93\xfa\x96{a\xb1",-1,16);
    narrow(932,0,japanese,-1,16,NONE);
    narrow(949,0,greek,-1,16,NONE);
    wide(936,8,"\xbf\xb4\xc7",3,16);
    wide(936,0,"\xbf\xb4\xc7",-1,16);
    wide(950,0,"\xb5H",-1,16);
    // A character of four bytes.
    wide(54936,0,"\x81\x30\x81\x30",-1,16);
    K(GetCPInfo)(932ull,info);
    printf("932: %u bytes, default %x, leads %x-%x %x-%x %x\n",info[0],info[4],info[6],info[7],info[8],info[9],info[10]);
    printf("leads: %d %d %d\n",(int)K(IsDBCSLeadByteEx)(932ull,0x81ull),(int)K(IsDBCSLeadByteEx)(932ull,0xb1ull),
        (int)K(IsDBCSLeadByteEx)(1252ull,0x81ull));
    static const unsigned pages[] = {0,42,437,850,874,1250,1258,1200,10000,20866,28605,50220,65000,65001,12345};
    printf("valid:");
    for (int i = 0; i < 15; ++i) printf(" %u=%d",pages[i],(int)K(IsValidCodePage)((Va)pages[i]));
    printf("\n");
    return 0;
}
