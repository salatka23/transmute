#pragma once
#include "dispatch.h"

typedef struct { const W* name; W type; } ParamData;
typedef struct {
    const W* name;
    ParamData* arguments;
    int id;
    D slot, convention, count;
    W flags, result;
} MethodData;
typedef struct { MethodData* methods; D count; } InterfaceData;
_Static_assert(sizeof(ParamData)==16 && sizeof(MethodData)==40 && sizeof(InterfaceData)==16 &&
               __builtin_offsetof(MethodData,flags)==32,"Win64 METHODDATA");

typedef struct {
    D (*query)(H,IdRef,H*);
    D (*retain)(H);
    D (*release)(H);
} Base;
typedef struct { const Base* v; } Unknown;
typedef struct {
    Base base;
    H reserved[4];
    D (*names)(H,int,W**,D,D*);
    H info[2];
    D (*ids)(H,const W**,D,int*);
    D (*invoke)(H,H,int,W,Params*,Variant*,Exception*,D*);
} TypeTable;
typedef struct { const TypeTable* v; } TypeInfo;
typedef struct {
    Base base;
    D (*count)(H,D*);
    D (*info)(H,D,D,TypeInfo**);
    D (*ids)(H,IdRef,const W**,D,D,int*);
    D (*invoke)(H,int,IdRef,D,W,Params*,Variant*,Exception*,D*);
} DispatchTable;
typedef struct { const DispatchTable* v; } Dispatch;
static const Id type_id={0x20401,0,0,{0xc0,0,0,0,0,0,0,0x46}};
API D CreateDispTypeInfo(const InterfaceData*,D,TypeInfo**);
API D CreateStdDispatch(H,H,H,Unknown**);
API H VirtualAlloc(H,U,D,D);
API int VirtualProtect(H,U,D,D*);
API int VirtualFree(H,U,D);
API H GetModuleHandleW(const W*);
API H GetProcAddress(H,const char*);
