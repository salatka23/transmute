#pragma once
#include "safearray.h"
typedef struct { Variant* arguments; int* named; D count,named_count; } Params;
typedef struct {
    W code,reserved;
    W *source,*description,*help_file;
    D help_context;
    H reserved_pointer,deferred;
    D status;
} Exception;
_Static_assert(sizeof(Params)==24 && sizeof(Exception)==64 && __builtin_offsetof(Exception,status)==56,"Win64 DISPPARAMS and EXCEPINFO");
API D VariantChangeType(Variant*,const Variant*,W,W);
API D VariantChangeTypeEx(Variant*,const Variant*,D,W,W);
API D DispGetParam(Params*,D,W,Variant*,D*);
API D DispGetIDsOfNames(H,const W**,D,int*);
API D DispInvoke(H,H,int,W,Params*,Variant*,Exception*,D*);
#define TYPE_MISMATCH 0x80020005u
#define OVERFLOW 0x8002000au
#define EXCEPTION 0x80020009u
#define PARAM_NOT_FOUND 0x80020004u
#define UNKNOWN_NAME 0x80020006u
static const Id null_id={0},dispatch_id={0x20400,0,0,{0xc0,0,0,0,0,0,0,0x46}};
static inline int text_equal(const W* a,const W* b) {
    for (D i=0;;++i) if (a[i]!=b[i]) return 0; else if (!b[i]) return 1;
}
