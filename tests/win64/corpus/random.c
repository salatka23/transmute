#include "compat.h"
typedef BOOL (*Acquire)(HANDLE*,const void*,const void*,DWORD,DWORD);
typedef BOOL (*Release)(HANDLE,DWORD);
typedef BOOL (*Random)(HANDLE,DWORD,BYTE*);
typedef DWORD (*SecureRandom)(HANDLE,BYTE*,DWORD,DWORD);
typedef BOOL (*ProcessRandom)(BYTE*,size_t);
API void* VirtualAlloc(void*,size_t,DWORD,DWORD);
API BOOL VirtualProtect(void*,size_t,DWORD,DWORD*);
API BOOL VirtualFree(void*,size_t,DWORD);

int main(void) {
    HMODULE adv = LoadLibraryA("advapi32.dll"), cng = LoadLibraryA("bcrypt.dll");
    Acquire acquire = (Acquire)GetProcAddress(adv,"CryptAcquireContextW");
    Acquire ansi = (Acquire)GetProcAddress(adv,"CryptAcquireContextA");
    Random random = (Random)GetProcAddress(adv,"CryptGenRandom");
    Release release = (Release)GetProcAddress(adv,"CryptReleaseContext");
    SecureRandom secure = (SecureRandom)GetProcAddress(cng,"BCryptGenRandom");
    if (!acquire || !ansi || !random || !release || !secure) return 21;
    HANDLE ctx = NULL, other = NULL;
    if (acquire(&ctx,NULL,NULL,1,0) || GetLastError() != 0x80090016 || ctx) return 22;
    if (acquire(&ctx,L"persistent",NULL,1,0xf0000000) || GetLastError() != 0x80090009 || ctx) return 23;
    if (!acquire(&ctx,NULL,NULL,1,0xf0000040) || !ctx ||
        !ansi(&other,NULL,NULL,24,0xf0000000) || !other || other == ctx) return 24;
    BYTE* bytes = VirtualAlloc(NULL,12288,0x3000,4);
    DWORD previous;
    if (!bytes || !VirtualProtect(bytes+8192,4096,2,&previous)) return 25;
    bytes[0] = 0xfe; bytes[8191] = 0xef;
    if (!random(ctx,8190,bytes+1) || bytes[0] != 0xfe || bytes[8191] != 0xef) return 26;
    BYTE first[32];
    for (unsigned i = 0; i < sizeof(first); ++i) first[i] = bytes[1+i];
    if (!random(ctx,sizeof(first),bytes+1) || !memcmp(bytes+1,first,sizeof(first))) return 27;
    if (random(ctx,8192,bytes+1) || GetLastError() != 87 || bytes[8191] != 0xef) return 28;
    if (secure(NULL,bytes+1,sizeof(first),2) || !memcmp(bytes+1,first,sizeof(first)) ||
        secure(NULL,bytes+1,1,0) != 0xc0000008) return 29;
    if (!release(ctx,0) || random(ctx,32,bytes) || GetLastError() != 87) return 30;
    if (release(other,1) || GetLastError() != 0x80090009 || release(other,0) || GetLastError() != 87) return 31;
    HMODULE primitives=LoadLibraryA("bcryptprimitives.dll");
    ProcessRandom process=(ProcessRandom)GetProcAddress(primitives,"ProcessPrng");
    if (!process || GetProcAddress(cng,"ProcessPrng") || GetProcAddress(adv,"ProcessPrng")) return 33;
    if (!process(NULL,0) || !process(bytes+1,8190) || bytes[0]!=0xfe || bytes[8191]!=0xef) return 34;
    for (unsigned i=0;i<sizeof(first);++i) first[i]=bytes[1+i];
    if (!process(bytes+1,sizeof(first)) || !memcmp(bytes+1,first,sizeof(first))) return 35;
    // A 64-bit length must not wrap into an in-range 32-bit request.
    if (process(bytes+1,0x100000020ull) || process(bytes+8191,2) || bytes[8191]!=0xef) return 36;
    if (!VirtualFree(bytes,0,0x8000)) return 32;
    printf("RNG handles=2 ephemeral bytes=8190 bounds=ok\n");
    return 0;
}
