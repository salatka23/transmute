#pragma once
#include "activation.h"

typedef struct {
    W* name;
    D type;
    U size,mtime,ctime,atime;
    D mode,locks;
    Id clsid;
    D state,reserved;
} Stat;
_Static_assert(sizeof(Stat)==80 && __builtin_offsetof(Stat,mode)==48,"Win64 STATSTG");
typedef struct Stream Stream;
typedef struct {
    D (*query)(H,IdRef,H*);
    D (*retain)(H);
    D (*release)(H);
    D (*read)(H,void*,D,D*);
    D (*write)(H,const void*,D,D*);
    D (*seek)(H,long long,D,U*);
    D (*size)(H,U);
    D (*copy)(H,H,U,U*,U*);
    D (*commit)(H,D);
    D (*revert)(H);
    D (*lock)(H,U,U,D);
    D (*unlock)(H,U,U,D);
    D (*stat)(H,Stat*,D);
    D (*clone)(H,Stream**);
} StreamTable;
struct Stream { const StreamTable *v; };
static const Id istream={12,0,0,{0xc0,0,0,0,0,0,0,0x46}};
static const Id isequential={0x0c733a30,0x2a1c,0x11ce,{0xad,0xe5,0,0xaa,0,0x44,0x77,0x3d}};
API D CreateStreamOnHGlobal(H,int,Stream**);
API D GetHGlobalFromStream(H,H*);
API H GlobalAlloc(D,U);
API H GlobalFree(H);
API H GlobalLock(H);
API int GlobalUnlock(H);
API U GlobalSize(H);
API H GetStdHandle(D);
API int WriteFile(H,const void*,D,D*,H);
#define CHECK(expr) do { if (!(expr)) return __LINE__; } while(0)
#define FAILED(hr) ((int)(hr)<0)
#define INVALID_FUNCTION 0x80030001u
#define SEEK_ERROR 0x80030019u
#define STG_INVALID_POINTER 0x80030009u
