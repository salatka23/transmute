#include "std_dispatch.h"

typedef struct { const Base* v; D refs; Unknown* inner; } Controller;
static H revoke_page;
static D retain(H self) {
    if (revoke_page) {
        D previous;
        VirtualProtect(revoke_page,4096,1,&previous);
        revoke_page=0;
    }
    return ++((Controller*)self)->refs;
}
static D release(H self) { return --((Controller*)self)->refs; }
static D query(H self,IdRef iid,H* out) {
    *out=0;
    Controller* owner=self;
    if (same_id(iid,&dispatch_id) && owner->inner) return owner->inner->v->query(owner->inner,iid,out);
    if (!same_id(iid,&iunknown)) return NO_INTERFACE;
    *out=self;
    retain(self);
    return 0;
}
static const Base unknown={query,retain,release};
static Controller controller={&unknown,1,0};

typedef struct {
    int (*pair)(H,int,int);
    int (*get)(H);
    void (*set)(H,int);
    W* (*label)(H,const W*);
    void (*adjust)(H,int*);
    int (*sum5)(H,int,int,int,int,int);
} ObjectTable;
typedef struct { const ObjectTable* v; int value; Dispatch* nested; } Object;
static D calls;
static int pair(H self,int left,int right) {
    Dispatch* d=((Object*)self)->nested;
    Params args={0};
    Variant result={0};
    if (d->v->invoke(d,11,&null_id,0x409,2,&args,&result,0,0) || result.type!=3) return -1;
    ++calls;
    return left*100+right+result.integer;
}
static int get(H self) { ++calls; return ((Object*)self)->value; }
static void set(H self,int value) { ++calls; ((Object*)self)->value=value; }
static W* label(H self,const W* text) {
    if (!text_equal(text,L"abc")) return 0;
    ++calls;
    return SysAllocStringLen(L"item-π",6);
}
static void adjust(H self,int* value) { ++calls; *value+=((Object*)self)->value; }
static int sum5(H self,int a,int b,int c,int d,int e) { ++calls; return a+2*b+3*c+4*d+5*e; }
static const ObjectTable methods={pair,get,set,label,adjust,sum5};
static Object object={&methods,11,0};

D entry(void) {
    ParamData params[]={{L"left",3},{L"right",3},{L"third",3},{L"fourth",3},{L"fifth",3}};
    ParamData text={L"text",8}, ref={L"number",0x4003};
    MethodData records[]={
        {L"Pair",params,7,0,4,2,1,3},
        {L"Value",0,11,1,4,0,2,3},
        {L"Value",params,11,2,4,1,4,24},
        {L"Label",&text,15,3,4,1,1,8},
        {L"Adjust",&ref,16,4,4,1,1,24},
        {L"Σum",params,18,5,4,5,1,3}
    };
    InterfaceData metadata={records,6};
    TypeInfo* info=0;
    CHECK(!CreateDispTypeInfo(&metadata,0x409,&info) && info);
    H ole=GetModuleHandleW(L"oleaut32.dll");
    CHECK(GetProcAddress(ole,"CreateDispTypeInfo")==GetProcAddress(ole,(const char*)31));
    CHECK(GetProcAddress(ole,"CreateStdDispatch")==GetProcAddress(ole,(const char*)32));
    CHECK(!GetProcAddress(ole,"AUTO.Type.3"));
    TypeInfo* failed=(TypeInfo*)1;
    records[0].arguments=0;
    params[0].name=L"changed";
    CHECK(FAILED(CreateDispTypeInfo(&metadata,0x409,&failed)) && !failed);
    records[0].name=L"changed";
    H result=0;
    CHECK(!info->v->base.query(info,&type_id,&result) && result==info);
    CHECK(info->v->base.release(info)>0);
    CHECK(info->v->base.query(info,&dispatch_id,&result)==NO_INTERFACE && !result);
    W* names[3];
    D count;
    CHECK(!info->v->names(info,7,names,3,&count) && count==3);
    CHECK(text_equal(names[0],L"Pair") && text_equal(names[1],L"left") && text_equal(names[2],L"right"));
    for (D i=0;i<3;++i) SysFreeString(names[i]);

    // Revoke the destination from an external ITypeInfo::AddRef.
    Controller external={&unknown,1,0};
    H page=VirtualAlloc(0,4096,0x3000,4);
    revoke_page=page;
    CHECK(page && FAILED(CreateStdDispatch(&controller,&object,&external,page)) && !revoke_page);
    CHECK(external.refs==1 && VirtualFree(page,0,0x8000));
    CHECK(!CreateStdDispatch(&controller,&object,info,&controller.inner));
    CHECK(controller.inner && controller.refs==1);
    Unknown* inner=controller.inner;
    CHECK(!inner->v->query(inner,&iunknown,&result) && result==inner && inner->v->release(inner)>0);
    page=VirtualAlloc(0,4096,0x3000,4);
    revoke_page=page;
    CHECK(page && FAILED(inner->v->query(inner,&dispatch_id,page)) && !revoke_page);
    CHECK(controller.refs==1 && VirtualFree(page,0,0x8000));
    Dispatch* d;
    CHECK(!controller.v->query(&controller,&dispatch_id,(H*)&d) && d && controller.refs==2);
    object.nested=d;
    CHECK(!d->v->base.query(d,&iunknown,&result) && result==&controller && controller.refs==3);
    controller.v->release(&controller);
    CHECK(!d->v->count(d,&count) && count==1);
    CHECK(d->v->info(d,1,0x409,&failed)==BAD_INDEX && !failed);
    TypeInfo* same=0;
    CHECK(!d->v->info(d,0,0x409,&same) && same==info);
    CHECK(same->v->base.release(same)>0);
    const W* requested[3]={L"pair",L"RiGhT",L"LEFT"};
    int ids[3];
    CHECK(!d->v->ids(d,&null_id,requested,3,0x409,ids) && ids[0]==7 && ids[1]==1 && !ids[2]);
    requested[1]=L"Missing";
    CHECK(d->v->ids(d,&null_id,requested,2,0x409,ids)==UNKNOWN_NAME && ids[0]==7 && ids[1]==-1);
    requested[0]=L"σUM";
    CHECK(!DispGetIDsOfNames(info,requested,1,ids) && ids[0]==18);
    CHECK(FAILED(d->v->ids(d,&unknown_id,requested,1,0x409,ids)));
    Variant arguments[5]={{.type=3,.integer=7},{.type=8,.text=SysAllocStringLen(L"34",2)}};
    Params args={arguments,0,2,0};
    Variant answer={0};
    D error=91;
    CHECK(!d->v->invoke(d,7,&null_id,0x409,1,&args,&answer,0,&error));
    CHECK(answer.type==3 && answer.integer==3418 && calls==2);
    int named=0;
    args.named=&named; args.named_count=1;
    CHECK(!DispInvoke(&object,info,7,1,&args,&answer,0,&error) && answer.integer==745 && calls==4);
    arguments[1].text[0]='x';
    CHECK(d->v->invoke(d,7,&null_id,0x409,1,&args,&answer,0,&error)==TYPE_MISMATCH && error==1);
    CHECK(calls==4 && !VariantClear(arguments+1));
    args.count=1;
    named=-3;
    CHECK(!d->v->invoke(d,11,&null_id,0x409,4,&args,0,0,0) && object.value==7);
    args.named_count=0;
    CHECK(FAILED(d->v->invoke(d,11,&null_id,0x409,4,&args,0,0,0)));
    CHECK(FAILED(d->v->invoke(d,7,&null_id,0x409,1,&args,0,0,0)));
    CHECK(FAILED(d->v->invoke(d,-1,&null_id,0x409,1,&args,0,0,0)));
    int number=35;
    arguments[0]=(Variant){.type=0x4003,.pointer=&number};
    CHECK(!d->v->invoke(d,16,&null_id,0x409,1,&args,0,0,&error) && number==42);
    arguments[0]=(Variant){.type=8,.text=SysAllocStringLen(L"abc",3)};
    CHECK(!d->v->invoke(d,15,&null_id,0x409,1,&args,&answer,0,0) && answer.type==8);
    CHECK(!VariantClear(arguments) && SysStringLen(answer.text)==6);
    D written;
    CHECK(WriteFile(GetStdHandle((D)-11),answer.text,12,&written,0) && written==12);
    CHECK(!VariantClear(&answer));
    for (int i=0;i<5;++i) arguments[i]=(Variant){.type=3,.integer=5-i};
    args.count=5;
    CHECK(!d->v->invoke(d,18,&null_id,0x409,1,&args,&answer,0,0) && answer.integer==55);
    CHECK(calls==8 && d->v->base.release(d)==1 && controller.refs==1);
    CHECK(!inner->v->release(inner) && !info->v->base.release(info));
    return 0;
}
