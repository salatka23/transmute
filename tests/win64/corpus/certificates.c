// Keys and certificates across advapi32, bcrypt and crypt32: published
// vectors, a persistent key container, and a self-signed certificate whose
// private key is found again through its provider information.
#include "compat.h"
#define IMPORT(dll,ret,name,...) typedef ret (*name##_t)(__VA_ARGS__); name##_t name = (name##_t)GetProcAddress(dll,#name); if (!name) return 10
typedef struct { DWORD size; BYTE* data; } Blob;
typedef struct { char* id; Blob parameters; } Algorithm;
typedef struct { Algorithm algorithm; DWORD size; BYTE* key; DWORD unused; } PublicKey;
typedef struct { DWORD version; Blob serial; Algorithm signature; Blob issuer; long long from, to; Blob subject; PublicKey key; } Info;
typedef struct { DWORD encoding; BYTE* data; DWORD size; Info* info; HANDLE store; } Certificate;
typedef struct { WCHAR *container, *provider; DWORD type, flags, count; void* parameters; DWORD spec; } KeyInfo;

static int equal(const BYTE* a, const char* hex, DWORD size) {
    for (DWORD i = 0; i < size; ++i) {
        unsigned value = 0;
        for (int k = 0; k < 2; ++k) { char ch = hex[2*i+k]; value = value*16+(ch <= '9' ? ch-'0' : ch-'a'+10); }
        if (a[i] != value) return 0;
    }
    return 1;
}
static BYTE memory[8192] __attribute__((aligned(16)));

int main(void) {
    HMODULE adv = LoadLibraryA("advapi32.dll"), cng = LoadLibraryA("bcrypt.dll"), crypt = LoadLibraryA("crypt32.dll");
    IMPORT(cng,DWORD,BCryptOpenAlgorithmProvider,HANDLE*,const WCHAR*,const WCHAR*,DWORD);
    IMPORT(cng,DWORD,BCryptHash,HANDLE,BYTE*,DWORD,BYTE*,DWORD,BYTE*,DWORD);
    IMPORT(cng,DWORD,BCryptSetProperty,HANDLE,const WCHAR*,const void*,DWORD,DWORD);
    IMPORT(cng,DWORD,BCryptGenerateSymmetricKey,HANDLE,HANDLE*,BYTE*,DWORD,BYTE*,DWORD,DWORD);
    IMPORT(cng,DWORD,BCryptEncrypt,HANDLE,BYTE*,DWORD,void*,BYTE*,DWORD,BYTE*,DWORD,DWORD*,DWORD);
    IMPORT(cng,DWORD,BCryptDestroyKey,HANDLE);
    IMPORT(cng,DWORD,BCryptVerifySignature,HANDLE,void*,BYTE*,DWORD,BYTE*,DWORD,DWORD);
    IMPORT(adv,BOOL,CryptAcquireContextW,HANDLE*,const WCHAR*,const WCHAR*,DWORD,DWORD);
    IMPORT(adv,BOOL,CryptReleaseContext,HANDLE,DWORD);
    IMPORT(adv,BOOL,CryptGenKey,HANDLE,DWORD,DWORD,HANDLE*);
    IMPORT(adv,BOOL,CryptGetUserKey,HANDLE,DWORD,HANDLE*);
    IMPORT(adv,BOOL,CryptDestroyKey,HANDLE);
    IMPORT(adv,BOOL,CryptCreateHash,HANDLE,DWORD,HANDLE,DWORD,HANDLE*);
    IMPORT(adv,BOOL,CryptHashData,HANDLE,const BYTE*,DWORD,DWORD);
    IMPORT(adv,BOOL,CryptSignHashW,HANDLE,DWORD,const WCHAR*,DWORD,BYTE*,DWORD*);
    IMPORT(adv,BOOL,CryptVerifySignatureW,HANDLE,BYTE*,DWORD,HANDLE,const WCHAR*,DWORD);
    IMPORT(adv,BOOL,CryptDestroyHash,HANDLE);
    IMPORT(crypt,Certificate*,CertCreateSelfSignCertificate,HANDLE,Blob*,DWORD,KeyInfo*,Algorithm*,void*,void*,void*);
    IMPORT(crypt,BOOL,CryptVerifyCertificateSignature,HANDLE,DWORD,BYTE*,DWORD,PublicKey*);
    IMPORT(crypt,BOOL,CryptAcquireCertificatePrivateKey,Certificate*,DWORD,void*,HANDLE*,DWORD*,BOOL*);
    IMPORT(crypt,BOOL,CertGetCertificateContextProperty,Certificate*,DWORD,void*,DWORD*);
    IMPORT(crypt,BOOL,CertFreeCertificateContext,Certificate*);
    IMPORT(crypt,BOOL,CryptImportPublicKeyInfo,HANDLE,DWORD,PublicKey*,HANDLE*);
    IMPORT(crypt,BOOL,CryptImportPublicKeyInfoEx2,DWORD,PublicKey*,DWORD,void*,HANDLE*);
    IMPORT(crypt,BOOL,CryptBinaryToStringA,const BYTE*,DWORD,DWORD,char*,DWORD*);
    IMPORT(crypt,BOOL,CryptStringToBinaryA,const char*,DWORD,DWORD,BYTE*,DWORD*,DWORD*,DWORD*);

    // FIPS 180-4 "abc" and FIPS 197 appendix C.1.
    HANDLE sha, aes, key, provider, hash;
    BYTE value[256], digest[32];
    DWORD size, used, spec;
    BOOL release;
    if (BCryptOpenAlgorithmProvider(&sha,L"SHA256",NULL,0) || BCryptHash(sha,NULL,0,(BYTE*)"abc",3,digest,32) ||
        !equal(digest,"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",32)) return 20;
    BYTE secret[16], plain[16];
    for (int i = 0; i < 16; ++i) { secret[i] = (BYTE)i; plain[i] = (BYTE)(i*17); }
    if (BCryptOpenAlgorithmProvider(&aes,L"AES",NULL,0) ||
        BCryptSetProperty(aes,L"ChainingMode",L"ChainingModeECB",32,0) ||
        BCryptGenerateSymmetricKey(aes,&key,NULL,0,secret,16,0) ||
        BCryptEncrypt(key,plain,16,NULL,NULL,0,value,16,&size,0) || size != 16 ||
        !equal(value,"69c4e0d86a7b0430d8cdb78070b4c55a",16) || BCryptDestroyKey(key)) return 21;

    // A named container keeps its key after the last handle is closed.
    static const WCHAR name[] = L"Transmute certificate test";
    CryptAcquireContextW(&provider,name,NULL,24,16);
    if (!CryptAcquireContextW(&provider,name,NULL,24,8) || !CryptGenKey(provider,2,0x04000000,&key) ||
        !CryptDestroyKey(key) || !CryptReleaseContext(provider,0)) return 22;
    if (!CryptAcquireContextW(&provider,name,NULL,24,0) || !CryptGetUserKey(provider,2,&key)) return 23;
    DWORD length = sizeof value;
    if (!CryptCreateHash(provider,0x800c,NULL,0,&hash) || !CryptHashData(hash,(BYTE*)"abc",3,0) ||
        !CryptSignHashW(hash,2,NULL,0,value,&length) || length != 128 ||
        !CryptVerifySignatureW(hash,value,length,key,NULL,0)) return 24;
    value[5] ^= 1;
    if (CryptVerifySignatureW(hash,value,length,key,NULL,0) || GetLastError() != 0x80090006) return 25;
    value[5] ^= 1;
    CryptDestroyKey(key);
    CryptDestroyHash(hash);

    // CN=Test
    BYTE subject[] = {0x30,0x0f,0x31,0x0d,0x30,0x0b,0x06,0x03,0x55,0x04,0x03,0x13,0x04,'T','e','s','t'};
    Blob issuer = {sizeof subject,subject};
    Algorithm sha256 = {(char*)"1.2.840.113549.1.1.11",{0,NULL}};
    Certificate* certificate = CertCreateSelfSignCertificate(provider,&issuer,0,NULL,&sha256,NULL,NULL,NULL);
    if (!certificate || certificate->info->to-certificate->info->from != 365ll*86400*10000000) return 26;
    CryptReleaseContext(provider,0);
    PublicKey* public_key = &certificate->info->key;
    if (!CryptVerifyCertificateSignature(NULL,1,certificate->data,certificate->size,public_key)) return 27;
    certificate->data[certificate->size-1] ^= 1;
    if (CryptVerifyCertificateSignature(NULL,1,certificate->data,certificate->size,public_key) ||
        GetLastError() != 0x80090006) return 28;
    certificate->data[certificate->size-1] ^= 1;
    size = sizeof memory;
    KeyInfo* info = (KeyInfo*)memory;
    if (!CertGetCertificateContextProperty(certificate,2,info,&size) || info->spec != 2 || info->type != 24) return 29;
    for (int i = 0; i < (int)(sizeof name/2); ++i) if (info->container[i] != name[i]) return 30;
    if (!CryptAcquireCertificatePrivateKey(certificate,0,NULL,&provider,&spec,&release) || spec != 2 || !release) return 31;

    // The certificate's public key accepts the container's signature, both
    // through CryptoAPI and, in network byte order, through CNG.
    if (!CryptImportPublicKeyInfo(provider,1,public_key,&key) || !CryptCreateHash(provider,0x800c,NULL,0,&hash) ||
        !CryptHashData(hash,(BYTE*)"abc",3,0) || !CryptVerifySignatureW(hash,value,length,key,NULL,0)) return 32;
    CryptDestroyKey(key);
    CryptDestroyHash(hash);
    CryptReleaseContext(provider,0);
    BYTE turned[128];
    for (int i = 0; i < 128; ++i) turned[i] = value[127-i];
    struct { const WCHAR* id; } padding = {L"SHA256"};
    if (!CryptImportPublicKeyInfoEx2(1,public_key,0,NULL,&key) ||
        BCryptVerifySignature(key,&padding,digest,32,turned,128,2) ||
        BCryptVerifySignature(key,&padding,digest,31,turned,128,2) == 0) return 33;
    BCryptDestroyKey(key);
    if (!CertFreeCertificateContext(certificate) || !CryptAcquireContextW(&provider,name,NULL,24,16) || provider ||
        CryptAcquireContextW(&provider,name,NULL,24,0) || GetLastError() != 0x80090016) return 34;

    // Text: a short buffer reports the size, headers are skipped on reading.
    char text[128];
    size = 4;
    if (CryptBinaryToStringA(digest,5,1,text,&size) || GetLastError() != 234 || size != 11) return 35;
    if (!CryptBinaryToStringA(digest,5,1,text,&size) || size != 10 || strcmp(text,"ungWv48=\r\n")) return 36;
    size = sizeof text;
    if (!CryptBinaryToStringA(digest,5,0x4000000c,text,&size) || strcmp(text,"ba7816bf8f")) return 37;
    size = 5;
    if (!CryptBinaryToStringA(digest,5,2,text,&size) || size != 5 || memcmp(text,digest,5)) return 38;
    static const char armored[] = "note\n-----BEGIN DATA-----\nungWv48=\n-----END DATA-----\n";
    size = sizeof value;
    if (!CryptStringToBinaryA(armored,0,6,value,&size,&used,&spec) || size != 5 || used != 5 || spec != 0 ||
        memcmp(value,digest,5)) return 39;
    printf("vectors=ok container=kept certificate=verified key=found text=ok\n");
    return 0;
}
