#pragma once
#include "activation.h"

typedef struct { D count; int lower; } Bound;
typedef struct {
    W dimension,features;
    D width,locks;
    H data;
    Bound bounds[1];
} Array;
typedef struct {
    W type,pad[3];
    union { H pointer; Array* array; W* text; U number; int integer; };
    U extra;
} Variant;
_Static_assert(sizeof(Array)==32 && __builtin_offsetof(Array,data)==16 &&
               __builtin_offsetof(Array,bounds)==24 && sizeof(Variant)==24,"Win64 Automation ABI");
API Array* SafeArrayCreate(W,D,const Bound*);
API Array* SafeArrayCreateVector(W,int,D);
API D SafeArrayDestroy(Array*);
API D SafeArrayGetDim(Array*);
API D SafeArrayGetElemsize(Array*);
API D SafeArrayGetVartype(Array*,W*);
API D SafeArrayGetLBound(Array*,D,int*);
API D SafeArrayGetUBound(Array*,D,int*);
API D SafeArrayAccessData(Array*,void**);
API D SafeArrayUnaccessData(Array*);
API D SafeArrayLock(Array*);
API D SafeArrayUnlock(Array*);
API D SafeArrayGetElement(Array*,const int*,H);
API D SafeArrayPutElement(Array*,const int*,const void*);
API D SafeArrayPtrOfIndex(Array*,const int*,H*);
API D SafeArrayCopy(Array*,Array**);
API D SafeArrayRedim(Array*,const Bound*);
API W* SysAllocStringLen(const W*,D);
API void SysFreeString(W*);
API D SysStringLen(const W*);
API void VariantInit(Variant*);
API D VariantCopy(Variant*,const Variant*);
API D VariantCopyInd(Variant*,const Variant*);
API D VariantClear(Variant*);
API H GetStdHandle(D);
API int WriteFile(H,const void*,D,D*,H);
#define CHECK(expr) do { if (!(expr)) return __LINE__; } while(0)
#define FAILED(hr) ((int)(hr)<0)
#define INVALID_ARG 0x80070057u
#define BAD_INDEX 0x8002000bu
#define ARRAY_LOCKED 0x8002000du
#define BAD_TYPE 0x80020008u
