// Type libraries built at run time with CreateTypeLib2, saved, loaded back,
// registered and used for ITypeInfo::Invoke and DispCallFunc. Layouts are
// the public Win64 oaidl.h ones; the interface, enum and GUIDs are ours.
#include "safearray.h"

typedef struct { void** v; } Obj;
#define CALL(o,slot,T,...) (((T)((Obj*)(o))->v[slot])((H)(o),##__VA_ARGS__))
typedef D (*Q)(H,IdRef,H*);
typedef D (*R)(H);

typedef struct { H value; W vt,pad[3]; } TypeDesc;
typedef struct { TypeDesc type; H ex; W flags,pad[3]; } ElemDesc;
typedef struct {
    int memid; D pad0; H scodes; ElemDesc* params;
    D funckind,invkind,callconv;
    short count,optional,vft,scode_count;
    D pad1; ElemDesc result; W flags,pad2[3];
} FuncDesc;
typedef struct {
    int memid; D pad0; H schema; Variant* value; ElemDesc type; W flags,pad1; D kind;
} VarDesc;
typedef struct {
    Id guid; D lcid,reserved; int ctor,dtor; H schema; D instance,kind;
    W funcs,vars,impls,vft,align,flags,major,minor;
    TypeDesc alias; H idl[2];
} TypeAttr;
typedef struct { Variant* args; int* names; D count,named; } Params;
_Static_assert(sizeof(ElemDesc)==32 && sizeof(FuncDesc)==88 && __builtin_offsetof(FuncDesc,result)==48 &&
               __builtin_offsetof(FuncDesc,flags)==80 && sizeof(VarDesc)==64 &&
               __builtin_offsetof(VarDesc,kind)==60 && sizeof(TypeAttr)==96 &&
               __builtin_offsetof(TypeAttr,kind)==44 && __builtin_offsetof(TypeAttr,alias)==64,"oaidl Win64");

API D CreateTypeLib2(D,const W*,H*);
API D LoadTypeLib(const W*,H*);
API D LoadTypeLibEx(const W*,D,H*);
API D LoadRegTypeLib(IdRef,W,W,D,H*);
API D RegisterTypeLib(H,const W*,const W*);
API D UnRegisterTypeLib(IdRef,W,W,D,D);
API D QueryPathOfRegTypeLib(IdRef,W,W,D,W**);
API D DispCallFunc(H,U,D,W,D,W*,Variant**,Variant*);
API D SafeArrayAllocDescriptor(D,Array**);
API D SafeArrayAllocData(Array*);
API D VarAdd(Variant*,Variant*,Variant*);
API D VarCmp(Variant*,Variant*,D,D);
API D VarFormatNumber(Variant*,int,int,int,int,D,W**);
typedef struct { int digits; D in,out; int used,shift,power; } NumParse;
API D VarParseNumFromStr(const W*,D,D,NumParse*,B*);
API D VarNumFromParseNum(NumParse*,B*,D,Variant*);

static const Id libid={0x5c2a1d01,0x7d10,0x4b6e,{0x9a,0x31,0x10,0x22,0x33,0x44,0x55,0x01}};
static const Id calc_iid={0x5c2a1d02,0x7d10,0x4b6e,{0x9a,0x31,0x10,0x22,0x33,0x44,0x55,0x02}};
static const Id itypeinfo={0x00020401,0,0,{0xc0,0,0,0,0,0,0,0x46}};
static const Id null_id={0};

// A guest ICalc object: Add(a, b, [out, retval] result).
static D add_calls;
static D calc_query(H self,IdRef iid,H* out) { *out=self; (void)iid; return 0; }
static D calc_ref(H self) { (void)self; return 1; }
static D calc_add(H self,int a,int b,int* result) {
    (void)self;
    ++add_calls;
    if (!result) return 0x80004003u;
    *result=a+b;
    return a<0 ? 0x80070057u : 0;
}
static void* calc_table[]={(void*)calc_query,(void*)calc_ref,(void*)calc_ref,(void*)calc_add};
static Obj calc={calc_table};

static int same_text(const W* a,const char* b) {
    if (!a) return 0;
    D n=SysStringLen(a),i=0;
    for (;b[i];++i) if (i>=n || a[i]!=(W)b[i]) return 0;
    return i==n;
}

D entry(void) {
    static const W path[]=L"C:\\fixture.tlb";
    H create=0;
    CHECK(!CreateTypeLib2(3,path,&create) && create);
    CHECK(!CALL(create,4,D(*)(H,const W*),L"Fixture"));
    CHECK(!CALL(create,5,D(*)(H,W,W),1,2));
    CHECK(!CALL(create,6,D(*)(H,IdRef),&libid));
    CHECK(!CALL(create,10,D(*)(H,D),0));

    // interface ICalc : IUnknown { HRESULT Add(int a, int b, [out, retval] int* result); }
    H stdole=0,unknown_info=0;
    CHECK(!LoadTypeLib(L"stdole2.tlb",&stdole));
    CHECK(!CALL(stdole,6,D(*)(H,IdRef,H*),&iunknown,&unknown_info) && unknown_info);
    H calc_create=0;
    CHECK(!CALL(create,3,D(*)(H,const W*,D,H*),L"ICalc",3,&calc_create) && calc_create);
    H duplicate=0;
    CHECK(CALL(create,3,D(*)(H,const W*,D,H*),L"icalc",3,&duplicate)==0x8002802cu && !duplicate);
    CHECK(!CALL(calc_create,3,D(*)(H,IdRef),&calc_iid));
    D href=0;
    CHECK(!CALL(calc_create,8,D(*)(H,H,D*),unknown_info,&href));
    CHECK(!CALL(calc_create,10,D(*)(H,D,D),0,href));
    TypeDesc int_type={0,3};
    ElemDesc params[3]={{{0,3},0,1},{{0,3},0,1},{{&int_type,26},0,2|8}};
    FuncDesc add={.memid=0x60020000,.params=params,.funckind=1,.invkind=1,.callconv=4,.count=3,
                  .result={{0,25}}};
    CHECK(!CALL(calc_create,9,D(*)(H,D,FuncDesc*),0,&add));
    const W* names[]={L"Add",L"a",L"b",L"result"};
    CHECK(!CALL(calc_create,15,D(*)(H,D,const W**,D),0,names,4));
    CHECK(!CALL(calc_create,25,R));

    // enum Colors { Red = 1, Green = 2 }
    H colors=0;
    CHECK(!CALL(create,3,D(*)(H,const W*,D,H*),L"Colors",0,&colors));
    for (int i=0;i<2;++i) {
        Variant value={.type=3,.integer=i+1};
        VarDesc constant={.memid=-1,.value=&value,.type={{0,3}},.kind=2};
        CHECK(!CALL(colors,14,D(*)(H,D,VarDesc*),i,&constant));
        CHECK(!CALL(colors,16,D(*)(H,D,const W*),i,i ? L"Green" : L"Red"));
    }
    CHECK(!CALL(colors,25,R));
    CHECK(!CALL(create,12,R));
    CALL(colors,2,R);
    CALL(calc_create,2,R);
    CALL(create,2,R);
    CALL(unknown_info,2,R);
    CALL(stdole,2,R);

    // Load the saved file and inspect it.
    H lib=0;
    CHECK(!LoadTypeLibEx(path,2,&lib) && lib);
    CHECK(CALL(lib,3,R)==2);
    W* text=0;
    CHECK(!CALL(lib,9,D(*)(H,int,W**,W**,D*,W**),-1,&text,0,0,0) && same_text(text,"Fixture"));
    SysFreeString(text);
    H info=0;
    CHECK(!CALL(lib,6,D(*)(H,IdRef,H*),&calc_iid,&info) && info);
    TypeAttr* attr=0;
    CHECK(!CALL(info,3,D(*)(H,TypeAttr**),&attr) && attr);
    CHECK(attr->kind==3 && attr->funcs==1 && attr->impls==1 && attr->vft==32 && same_id(&attr->guid,&calc_iid));
    CALL(info,19,D(*)(H,TypeAttr*),attr);
    FuncDesc* desc=0;
    CHECK(!CALL(info,5,D(*)(H,D,FuncDesc**),0,&desc) && desc);
    CHECK(desc->memid==0x60020000 && desc->count==3 && desc->vft==24 && desc->result.type.vt==25);
    CHECK(desc->params[2].type.vt==26 && ((TypeDesc*)desc->params[2].type.value)->vt==3 && desc->params[2].flags==10);
    CALL(info,20,D(*)(H,FuncDesc*),desc);
    W* list[4]={0};
    D count=0;
    CHECK(!CALL(info,7,D(*)(H,int,W**,D,D*),0x60020000,list,4,&count) && count==4);
    D written;
    for (D i=0;i<count;++i) {
        CHECK(WriteFile(GetStdHandle((D)-11),list[i],SysStringLen(list[i])*2,&written,0));
        SysFreeString(list[i]);
    }
    const W* lookup[]={L"ADD",L"B"};
    int ids[2]={0};
    CHECK(!CALL(info,10,D(*)(H,const W**,D,int*),lookup,2,ids) && ids[0]==0x60020000 && ids[1]==1);
    D base_href=0;
    H base=0;
    CHECK(!CALL(info,8,D(*)(H,D,D*),0,&base_href));
    CHECK(!CALL(info,14,D(*)(H,D,H*),base_href,&base) && base);
    CHECK(!CALL(base,12,D(*)(H,int,W**,W**,D*,W**),-1,&text,0,0,0) && same_text(text,"IUnknown"));
    SysFreeString(text);
    CALL(base,2,R);

    // ITypeInfo::Invoke calls the vtable member and returns the retval.
    Variant args[2]={{.type=3,.integer=5},{.type=2,.integer=37}};
    Params call={args,0,2,0};
    Variant result={0};
    D error=0;
    CHECK(!CALL(info,11,D(*)(H,H,int,W,Params*,Variant*,H,D*),&calc,0x60020000,1,&call,&result,0,&error));
    CHECK(result.type==3 && result.integer==42 && add_calls==1);
    args[1].integer=-1; // arguments arrive in reverse order
    CHECK(CALL(info,11,D(*)(H,H,int,W,Params*,Variant*,H,D*),&calc,0x60020000,1,&call,&result,0,&error)==0x80070057u);
    call.count=1;
    CHECK(CALL(info,11,D(*)(H,H,int,W,Params*,Variant*,H,D*),&calc,0x60020000,1,&call,&result,0,&error)==0x8002000eu);

    // DispCallFunc through the same slot.
    int sum=0;
    Variant a={.type=3,.integer=40},b={.type=3,.integer=2},out={.type=0x4003,.pointer=&sum};
    Variant* values[3]={&a,&b,&out};
    W types[3]={3,3,0x4003};
    Variant hr={0};
    CHECK(!DispCallFunc(&calc,24,4,10,3,types,values,&hr) && hr.type==10 && !hr.integer && sum==42);

    // The enum constants.
    H color_info=0;
    CHECK(!CALL(lib,4,D(*)(H,D,H*),1,&color_info) && color_info);
    VarDesc* var=0;
    CHECK(!CALL(color_info,6,D(*)(H,D,VarDesc**),1,&var) && var);
    CHECK(var->kind==2 && var->value->type==3 && var->value->integer==2);
    CALL(color_info,21,D(*)(H,VarDesc*),var);
    CALL(color_info,2,R);

    // Registration under HKCR\TypeLib.
    CHECK(!RegisterTypeLib(lib,path,0));
    W* found=0;
    CHECK(!QueryPathOfRegTypeLib(&libid,1,0,0,&found) && same_text(found,"C:\\fixture.tlb"));
    SysFreeString(found);
    H again=0;
    CHECK(!LoadRegTypeLib(&libid,1,2,0,&again) && again);
    CALL(again,2,R);
    CHECK(!UnRegisterTypeLib(&libid,1,2,0,3));
    CHECK(LoadRegTypeLib(&libid,1,2,0,&again)==0x8002801du);
    CALL(info,2,R);
    CALL(lib,2,R);
    (void)itypeinfo;
    (void)null_id;

    // SAFEARRAY descriptors filled by the caller and caller-owned arrays.
    Array* filled=0;
    CHECK(!SafeArrayAllocDescriptor(1,&filled) && filled && filled->dimension==1 && !filled->data);
    filled->width=4;
    filled->bounds[0].count=3;
    filled->bounds[0].lower=1;
    CHECK(!SafeArrayAllocData(filled) && filled->data);
    int index=3,item=77,back=0;
    CHECK(!SafeArrayPutElement(filled,&index,&item) && ((int*)filled->data)[2]==77);
    CHECK(!SafeArrayGetElement(filled,&index,&back) && back==77);
    CHECK(!SafeArrayDestroy(filled));
    int storage[2]={5,6};
    Array local={.dimension=1,.features=1,.width=4,.data=storage,.bounds={{2,0}}};
    H data=0;
    index=1;
    CHECK(!SafeArrayAccessData(&local,&data) && data==storage && local.locks==1);
    CHECK(!SafeArrayGetElement(&local,&index,&back) && back==6);
    CHECK(!SafeArrayUnaccessData(&local) && !local.locks);

    // VARIANT arithmetic, comparison, parsing and formatting.
    Variant x={.type=2,.integer=30000},y={.type=2,.integer=30000},z={0};
    CHECK(!VarAdd(&x,&y,&z) && z.type==3 && z.integer==60000);
    CHECK(VarCmp(&x,&z,0x409,0)==0 && VarCmp(&z,&x,0x409,0)==2 && VarCmp(&x,&y,0x409,0)==1);
    NumParse parse={.digits=30,.in=0x1fff};
    B digits[30];
    CHECK(!VarParseNumFromStr(L"1,234.50",0x409,0,&parse,digits));
    CHECK(parse.digits==5 && parse.power==-1 && parse.used==8 && digits[0]==1 && digits[4]==5);
    Variant number={0};
    CHECK(!VarNumFromParseNum(&parse,digits,1u<<5,&number) && number.type==5);
    W* formatted=0;
    CHECK(!VarFormatNumber(&number,2,-2,-2,-2,0,&formatted) && same_text(formatted,"1,234.50"));
    SysFreeString(formatted);
    return 0;
}
