#include "dispatch.h"

API H GetModuleHandleW(const W*);
API H GetProcAddress(H,const char*);
static const struct { U ordinal; const char *name; } exports[]={
    {12,"VariantChangeType"},{147,"VariantChangeTypeEx"},{28,"DispGetParam"},
    {29,"DispGetIDsOfNames"},{30,"DispInvoke"}
};
typedef struct {
    D (*query)(H,IdRef,H*);
    D (*retain)(H);
    D (*release)(H);
    H reserved[3];
    D (*invoke)(H,int,IdRef,D,W,Params*,Variant*,Exception*,D*);
} DispatchTable;
typedef struct { const DispatchTable* v; D refs,calls,mode; } Object;
static D retain(H self) { return ++((Object*)self)->refs; }
static D release(H self) { return --((Object*)self)->refs; }
static D query(H self,IdRef iid,H* out) {
    *out=0;
    if (!same_id(iid,&iunknown) && !same_id(iid,&dispatch_id)) return NO_INTERFACE;
    *out=self;
    retain(self);
    return 0;
}
static D invoke(H self,int member,IdRef iid,D locale,W flags,Params* params,Variant* out,Exception* ex,D* error) {
    Object* obj=self;
    ++obj->calls;
    if (member || !same_id(iid,&null_id) || locale!=0x409 || flags!=2 || !params || params->count ||
            params->named_count || !out || out->type) return INVALID_ARG;
    if (obj->mode==1) return TYPE_MISMATCH;
    if (obj->mode==2 || obj->mode==3) {
        out->type=9;
        out->pointer=obj;
        retain(obj);
        return obj->mode==3 ? EXCEPTION : 0;
    }
    Variant nested={.type=3,.integer=42};
    return VariantChangeType(out,&nested,0,8);
}
static const DispatchTable methods={query,retain,release,{0},invoke};
static Object object={&methods,1,0,0};

typedef struct {
    H unused[10];
    D (*ids)(H,const W**,D,int*);
    D (*invoke)(H,H,int,W,Params*,Variant*,Exception*,D*);
} InfoTable;
typedef struct { const InfoTable* v; D calls; } Info;
static D info_names(H self,const W** names,D count,int* ids) {
    ++((Info*)self)->calls;
    if (!count || !text_equal(names[0],L"Pair")) return UNKNOWN_NAME;
    ids[0]=23;
    if (count>1) ids[1]=0;
    return 0;
}
static D info_call(H self,H instance,int member,W flags,Params* params,Variant* out,Exception* ex,D* error) {
    ++((Info*)self)->calls;
    if (instance!=&object || flags!=1) return INVALID_ARG;
    if (member==24 && ex) {
        ex->source=SysAllocStringLen(L"Pair",4);
        ex->description=SysAllocStringLen(L"denied",6);
        ex->status=0x80070005u;
        return EXCEPTION;
    }
    if (member!=23) return 0x80020003u;
    Variant left={0},right={0};
    D hr=DispGetParam(params,0,3,&left,error);
    if (!hr) hr=DispGetParam(params,1,3,&right,error);
    if (!hr) {
        out->type=3;
        out->integer=left.integer*100+right.integer;
    }
    return hr;
}
static const InfoTable info_methods={{0},info_names,info_call};
static Info info={&info_methods,0};

D entry(void) {
    H ole=GetModuleHandleW(L"oleaut32.dll"), other=GetModuleHandleW(L"kernel32.dll");
    for (D i=0;i<sizeof(exports)/sizeof(*exports);++i) {
        H proc=GetProcAddress(ole,exports[i].name);
        CHECK(proc && proc==GetProcAddress(ole,(const char*)exports[i].ordinal));
        CHECK(!GetProcAddress(other,exports[i].name));
    }
    Variant value={.type=5,.number=0x4004000000000000ull}, result={0};
    CHECK(!VariantChangeType(&result,&value,0,3) && result.type==3 && result.integer==2);
    value.number=0xc00c000000000000ull;
    CHECK(!VariantChangeType(&result,&value,0,3) && result.integer==-4);
    value.number=0x7ff0000000000000ull;
    CHECK(VariantChangeType(&result,&value,0,3)==OVERFLOW);
    value.number=0x7ff8000000000001ull;
    CHECK(VariantChangeType(&result,&value,0,3)==OVERFLOW);
    value=(Variant){.type=3,.integer=256};
    CHECK(VariantChangeType(&result,&value,0,17)==OVERFLOW);
    CHECK(VariantChangeType(&result,&value,0,15)==BAD_TYPE);
    value=(Variant){.type=8,.text=SysAllocStringLen(L" -1,234.5 ",10)};
    CHECK(!VariantChangeTypeEx(&value,&value,0x409,0,3) && value.integer==-1234 && value.type==3);
    value=(Variant){.type=11,.number=65535};
    CHECK(!VariantChangeType(&result,&value,2,8) && result.type==8 && text_equal(result.text,L"True"));
    CHECK(!VariantChangeType(&result,&result,0,11) && (W)result.number==65535);
    value=(Variant){.type=8,.text=SysAllocStringLen(L"18446744073709551615",20)};
    CHECK(!VariantChangeType(&value,&value,0,21) && value.number==~0ull);
    CHECK(VariantChangeType(&result,&value,0,20)==OVERFLOW);
    CHECK(!VariantChangeType(&result,&value,0,8) && SysStringLen(result.text)==20);
    D written;
    CHECK(WriteFile(GetStdHandle((D)-11),result.text,40,&written,0) && written==40);
    CHECK(!VariantClear(&result));
    value=(Variant){.type=8,.text=SysAllocStringLen(L"77\0X",4)};
    CHECK(VariantChangeType(&result,&value,0,3)==TYPE_MISMATCH && !VariantClear(&value));
    int number=-935;
    value=(Variant){.type=0x4003,.pointer=&number};
    CHECK(!VariantChangeType(&value,&value,0,8) && text_equal(value.text,L"-935") && !VariantClear(&value));

    value=(Variant){.type=9,.pointer=&object};
    CHECK(VariantChangeTypeEx(&result,&value,0x409,1,3)==TYPE_MISMATCH && !object.calls);
    CHECK(!VariantChangeTypeEx(&result,&value,0x409,0,3) && result.integer==42 && object.calls==1 && object.refs==1);
    object.mode=1;
    CHECK(FAILED(VariantChangeTypeEx(&result,&value,0x409,0,3)) && object.calls==2 && object.refs==1);
    object.mode=2;
    CHECK(VariantChangeTypeEx(&result,&value,0x409,0,3)==TYPE_MISMATCH && object.calls==3 && object.refs==1);
    object.mode=3;
    CHECK(VariantChangeTypeEx(&result,&value,0x409,0,3)==EXCEPTION && object.calls==4 && object.refs==1);
    CHECK(!VariantChangeType(&result,&value,0,13) && result.pointer==&object && object.refs==2);
    CHECK(!VariantClear(&result) && object.refs==1);

    const W* names[2]={L"Pair",L"left"};
    int ids[2]={0,8};
    CHECK(!DispGetIDsOfNames(&info,names,2,ids) && ids[0]==23 && !ids[1]);
    names[0]=L"Missing";
    CHECK(DispGetIDsOfNames(&info,names,1,ids)==UNKNOWN_NAME);
    Variant arguments[2]={{.type=3,.integer=7},{.type=8,.text=SysAllocStringLen(L"35",2)}};
    Params params={arguments,0,2,0};
    D error=91;
    CHECK(!DispInvoke(&object,&info,23,1,&params,&result,0,&error) && result.type==3 && result.integer==3507);
    arguments[1].text[0]='x';
    CHECK(DispInvoke(&object,&info,23,1,&params,&result,0,&error)==TYPE_MISMATCH && error==1);
    Exception ex={0};
    CHECK(DispInvoke(&object,&info,24,1,&params,&result,&ex,&error)==EXCEPTION);
    CHECK(ex.status==0x80070005u && text_equal(ex.source,L"Pair") && text_equal(ex.description,L"denied"));
    SysFreeString(ex.source);
    SysFreeString(ex.description);
    CHECK(info.calls==5 && !VariantClear(arguments+1));
    int prop=-3;
    params=(Params){arguments,&prop,1,1};
    CHECK(!DispGetParam(&params,(D)prop,3,&result,&error) && result.integer==7);
    CHECK(DispGetParam(&params,4,3,&result,&error)==PARAM_NOT_FOUND);
    params.named_count=2;
    CHECK(FAILED(DispGetParam(&params,0,3,&result,&error)));
    CHECK(FAILED(DispInvoke(&object,0,23,1,&params,&result,0,&error)));
    CHECK(!VariantClear(&result) && !VariantClear(&value) && !object.refs);
    return 0;
}
