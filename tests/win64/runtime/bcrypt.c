// An independent Windows consumer of the standard CNG streaming hash API.
#include "api.h"

IMPORT u32 BCryptOpenAlgorithmProvider(handle*,const u16*,const u16*,u32);
IMPORT u32 BCryptCloseAlgorithmProvider(handle,u32);
IMPORT u32 BCryptGetProperty(handle,const u16*,void*,u32,u32*,u32);
IMPORT u32 BCryptCreateHash(handle,handle*,void*,u32,const void*,u32,u32);
IMPORT u32 BCryptHashData(handle,const void*,u32,u32);
IMPORT u32 BCryptFinishHash(handle,void*,u32,u32);
IMPORT u32 BCryptDestroyHash(handle);

static u8 state[4096];
static u8 digest[64];
int entry(void) {
    for (unsigned i=0;i<3;++i) {
        handle provider=0,hash=0;
        if (BCryptOpenAlgorithmProvider(&provider,i==2 ? W("SHA512") : W("SHA256"),0,i==1 ? 8 : 0)) return 1;
        u32 bytes=0, length=0, n=0;
        if (BCryptGetProperty(provider,W("ObjectLength"),&bytes,4,&n,0) || n!=4 || !bytes || bytes>4096) return 2;
        if (BCryptGetProperty(provider,W("HashDigestLength"),&length,4,&n,0) || length!=(i==2 ? 64 : 32)) return 3;
        if (!BCryptGetProperty(provider,W("HashDigestLength"),&length,1,&n,0)) return 4;
        if (BCryptCreateHash(provider,&hash,state,bytes,i==1 ? "key" : 0,i==1 ? 3 : 0,0x20)) return 5;
        if (BCryptCloseAlgorithmProvider(provider,0)) return 6;
        for (u32 j=0;j<2;++j) {
            if (!j && (BCryptHashData(hash,"a",1,0) || BCryptHashData(hash,"bc",2,0))) return 7;
            if (BCryptFinishHash(hash,digest,length,0)) return 8;
            if (!print_text((const char*)digest,length)) return 9;
        }
        if (BCryptDestroyHash(hash) || !BCryptDestroyHash(hash)) return 10;
    }
    return 0;
}
