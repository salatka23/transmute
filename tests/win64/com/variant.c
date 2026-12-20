#include "safearray.h"

API D CoRegisterClassObject(IdRef,H,D,D,D*);
API D CoRevokeClassObject(D);
API H VirtualAlloc(H,U,D,D);
API int VirtualProtect(H,U,D,D*);
API int VirtualFree(H,U,D);
API H GetModuleHandleW(const W*);
API H GetProcAddress(H,const char*);

static const Id dispatch_id={0x20400,0,0,{0xc0,0,0,0,0,0,0,0x46}}, no_id={0};
static const W message[4]={'R',0,0x3c0,0x30a4};
typedef struct { Variant* arguments; int* named; D count, named_count; } Params;
typedef struct {
    D (*query)(H,IdRef,H*);
    D (*retain)(H);
    D (*release)(H);
    D (*count)(H,D*);
    D (*info)(H,D,D,H*);
    D (*ids)(H,IdRef,const W**,D,D,int*);
    D (*invoke)(H,int,IdRef,D,W,Params*,Variant*,H,D*);
} Methods;
typedef struct { const Methods* v; D refs; } Dispatch;
static Array* busy;
static H revoke_page;
static D failures,observed,factory_refs=1;

static D retain(H self) {
    Dispatch* object=self;
    if (busy) {
        ++observed;
        if (SafeArrayGetDim(busy)!=1 || SafeArrayDestroy(busy)!=ARRAY_LOCKED) ++failures;
    }
    if (revoke_page) {
        D previous;
        VirtualProtect(revoke_page,4096,1,&previous);
        revoke_page=0;
    }
    return ++object->refs;
}
static D release(H self) { return --((Dispatch*)self)->refs; }
static D query(H self,IdRef iid,H* out) {
    *out=0;
    if (!same_id(iid,&dispatch_id) && !same_id(iid,&iunknown)) return NO_INTERFACE;
    *out=self;
    retain(self);
    return 0;
}
static D count(H self,D* out) { *out=0; return 0; }
static D info(H self,D index,D lcid,H* out) { return 0x8002000bu; }
static D ids(H self,IdRef iid,const W** names,D n,D lcid,int* out) {
    if (!same_id(iid,&no_id) || n!=1) return INVALID_ARG;
    for (D i=0;i<5;++i) if (names[0][i]!=L"Pick"[i]) return 0x80020006u;
    *out=7;
    return 0;
}
static D invoke(H self,int dispid,IdRef iid,D lcid,W flags,Params* params,Variant* result,H ex,D* err) {
    if (dispid!=7 || !same_id(iid,&no_id) || flags!=1 || !params || params->count!=2 || params->named_count)
        return 0x80020003u;
    // The logical first argument is stored last in DISPPARAMS.
    Variant index={0}, array={0};
    D hr=VariantCopyInd(&array,params->arguments+1);
    if (!hr) hr=VariantCopyInd(&index,params->arguments);
    if (!hr && (array.type!=0x2008 || index.type!=3)) hr=0x80020005u;
    if (!hr) {
        VariantInit(result);
        hr=SafeArrayGetElement(array.array,&index.integer,&result->text);
        if (!hr) result->type=8;
    }
    VariantClear(&array);
    VariantClear(&index);
    return hr;
}
static const Methods methods={query,retain,release,count,info,ids,invoke};
static Dispatch instance={&methods,0};
static D get_factory(H self,IdRef id,H* out) {
    *out=0;
    if (!same_id(id,&ifactory) && !same_id(id,&iunknown)) return NO_INTERFACE;
    *out=self;
    ++factory_refs;
    return 0;
}
static D insert(H self) { return ++factory_refs; }
static D drop(H self) { return --factory_refs; }
static D create(H self,H outer,IdRef id,H* out) {
    return outer ? NO_AGGREGATION : query(&instance,id,out);
}
static D lock(H self,int on) { return 0; }
static const FactoryTable table={get_factory,insert,drop,create,lock};
static Factory factory={&table};

D entry(void) {
    CHECK(!CoInitializeEx(0,0));
    H ole=GetModuleHandleW(L"oleaut32.dll");
    H indirect=GetProcAddress(ole,"VariantCopyInd");
    CHECK(indirect && indirect==GetProcAddress(ole,(const char*)11));
    D (*clear_property)(Variant*)=(D(*)(Variant*))GetProcAddress(GetModuleHandleW(L"ole32.dll"),"PropVariantClear");
    CHECK(clear_property && !GetProcAddress(ole,"PropVariantClear"));
    Variant filetime={.type=64,.number=0x12345678};
    CHECK(VariantClear(&filetime)==BAD_TYPE && !clear_property(&filetime) && !filetime.type);
    D cookie;
    CHECK(!CoRegisterClassObject(&outer_id,&factory,1,1,&cookie));
    Dispatch* object;
    CHECK(!CoCreateInstance(&outer_id,0,1,&dispatch_id,(H*)&object) && object && object->refs==1);
    Array* strings=SafeArrayCreateVector(8,-1,2);
    CHECK(strings && strings->width==8 && (strings->features&0x100));
    W* text=SysAllocStringLen(message,4);
    int index=0;
    CHECK(text && !SafeArrayPutElement(strings,&index,text));
    text[0]='X';
    SysFreeString(text);
    W* copy=0;
    CHECK(!SafeArrayGetElement(strings,&index,&copy) && SysStringLen(copy)==4 && copy[0]=='R' && copy[2]==0x3c0);
    CHECK(copy!=((W**)strings->data)[1]);
    SysFreeString(copy);
    Variant source={.type=0x2008,.array=strings};
    Variant args[2]={{.type=0x4003,.pointer=&index},{.type=0x400c,.pointer=&source}};
    Params params={args,0,2,0};
    const W* name=L"Pick";
    int member;
    CHECK(!object->v->ids(object,&no_id,&name,1,0,&member) && member==7);
    Variant result={0};
    CHECK(!object->v->invoke(object,member,&no_id,0,1,&params,&result,0,0));
    CHECK(result.type==8 && SysStringLen(result.text)==4);
    D written;
    CHECK(WriteFile(GetStdHandle((D)-11),result.text,8,&written,0) && written==8);
    Variant deep={0};
    CHECK(!VariantCopy(&deep,&source) && deep.array!=strings && deep.array->data!=strings->data);
    CHECK(((W**)deep.array->data)[1]!=((W**)strings->data)[1]);
    CHECK(!SafeArrayPutElement(strings,&index,0));
    CHECK(!SafeArrayLock(strings) && VariantClear(&source)==ARRAY_LOCKED && source.type==0x2008);
    CHECK(!SafeArrayUnlock(strings) && !VariantClear(&source) && !source.type);
    CHECK(!VariantClear(&deep) && !deep.type);
    Array* list=SafeArrayCreateVector(12,0,1);
    CHECK(list && list->width==24 && (list->features&0x800));
    CHECK(!SafeArrayPutElement(list,&index,&result) && !VariantClear(&result));
    CHECK(!SafeArrayGetElement(list,&index,&result) && result.type==8 && SysStringLen(result.text)==4);
    CHECK(!SafeArrayDestroy(list) && result.text[3]==0x30a4 && !VariantClear(&result));
    // A locked nested array must not partially release preceding siblings.
    list=SafeArrayCreateVector(12,0,2);
    Variant iface={.type=9,.pointer=object};
    CHECK(list && !SafeArrayPutElement(list,&index,&iface) && object->refs==2);
    source=(Variant){.type=0x2003,.array=SafeArrayCreateVector(3,0,2)};
    index=1;
    CHECK(source.array && !SafeArrayPutElement(list,&index,&source) && !VariantClear(&source));
    Variant* items=list->data;
    CHECK(!SafeArrayLock(items[1].array));
    CHECK(SafeArrayDestroy(list)==ARRAY_LOCKED && object->refs==2 && items[0].pointer==object);
    CHECK(VariantCopy(items+1,&iface)==ARRAY_LOCKED && object->refs==2 && items[1].type==0x2003);
    CHECK(!SafeArrayUnlock(items[1].array) && !SafeArrayDestroy(list) && object->refs==1);

    Bound bounds={2,0};
    Array* objects=SafeArrayCreate(9,1,&bounds);
    CHECK(objects && (objects->features&0x400));
    busy=objects;
    index=1;
    CHECK(!SafeArrayPutElement(objects,&index,object) && observed && !failures && object->refs==2);
    busy=0;
    H borrowed=0;
    CHECK(!SafeArrayGetElement(objects,&index,&borrowed) && object==borrowed && object->refs==3);
    CHECK(object->v->release(borrowed)==2);
    Array* second=0;
    CHECK(!SafeArrayCopy(objects,&second) && second && object->refs==3);
    bounds.count=1;
    CHECK(!SafeArrayRedim(objects,&bounds) && object->refs==2 && !SafeArrayDestroy(objects));
    CHECK(!SafeArrayDestroy(second) && object->refs==1);
    Array* unknowns=SafeArrayCreateVector(13,1,1);
    CHECK(unknowns && (unknowns->features&0x200));
    CHECK(!SafeArrayPutElement(unknowns,&index,object) && object->refs==2);
    CHECK(!SafeArrayPutElement(unknowns,&index,0) && object->refs==1 && !SafeArrayDestroy(unknowns));

    Variant byref={.type=0x4009,.pointer=&object};
    CHECK(!VariantCopy(&result,&byref) && result.type==0x4009 && object->refs==1);
    CHECK(!VariantCopyInd(&result,&result) && result.type==9 && result.pointer==object && object->refs==2);
    CHECK(!VariantClear(&result) && object->refs==1);
    static const Methods invalid_methods={0};
    Dispatch bad={&invalid_methods,1};
    Variant bad_source={.type=9,.pointer=&bad};
    CHECK(FAILED(VariantCopy(&result,&bad_source)) && !result.type && bad.refs==1);
    Variant* page=VirtualAlloc(0,4096,0x3000,4);
    CHECK(page);
    revoke_page=page;
    CHECK(FAILED(VariantCopyInd(page,&byref)) && !revoke_page && object->refs==1);
    CHECK(VirtualFree(page,0,0x8000));
    short signed_value=-257;
    Variant small={.type=0x4002,.pointer=&signed_value};
    Variant nested={.type=0x400c,.pointer=&small};
    CHECK(!VariantCopyInd(&result,&nested) && result.type==2 && (short)result.number==-257);
    nested.pointer=&nested;
    CHECK(FAILED(VariantCopyInd(&result,&nested)));
    Variant invalid={.type=15};
    CHECK(VariantCopy(&result,&invalid)==BAD_TYPE && VariantClear(&invalid)==BAD_TYPE);
    CHECK(!VariantClear(&result));
    CHECK(!object->v->release(object) && !instance.refs);
    CHECK(!CoRevokeClassObject(cookie) && factory_refs==1);
    CoUninitialize();
    return 0;
}
