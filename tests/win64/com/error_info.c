// An owned error object, an independent external implementation, and a
// dispatch method that reports contextual detail with a failing HRESULT.
#include "std_dispatch.h"

typedef struct {
    Base base;
    D (*guid)(H,IdRef);
    D (*source)(H,const W*);
    D (*description)(H,const W*);
    D (*help_file)(H,const W*);
    D (*context)(H,D);
} BuilderV;
typedef struct { const BuilderV* v; } Builder;
typedef struct {
    Base base;
    D (*guid)(H,Id*);
    D (*source)(H,W**);
    D (*description)(H,W**);
    D (*help_file)(H,W**);
    D (*context)(H,D*);
} InfoV;
typedef struct { const InfoV* v; } Info;
API D CreateErrorInfo(Builder**);
API D SetErrorInfo(D,Info*);
API D GetErrorInfo(D,Info**);
API H CreateThread(H,U,D(*)(H),H,D,D*);
API int GetExitCodeThread(H,D*);
API int CloseHandle(H);
API D WaitForSingleObject(H,D);

static const Id reader_id={0x1cf2b120,0x547d,0x101b,{0x8e,0x65,8,0,0x2b,0x2b,0xd1,0x19}};
static const Id writer_id={0x22f03340,0x547d,0x101b,{0x8e,0x65,8,0,0x2b,0x2b,0xd1,0x19}};
static const W source[]=L"Owned.Sample",description[]=L"Διαδρομή 🚋",help[]=L"C:\\help\\doc.chm";
static D publish(void) {
    Builder* builder=0;
    CHECK(!CreateErrorInfo(&builder) && builder);
    Id guid=service_id;
    CHECK(!builder->v->guid(builder,&guid));
    guid.a=1;
    W local[32];
    for (D i=0;i<sizeof(description)/2;++i) local[i]=description[i];
    CHECK(!builder->v->source(builder,source) && !builder->v->description(builder,local));
    CHECK(!builder->v->help_file(builder,help) && !builder->v->context(builder,0x88aa1234));
    local[0]='X';
    Info* error=0;
    CHECK(!builder->v->base.query(builder,&reader_id,(H*)&error) && error);
    CHECK(builder->v->base.release(builder)==1);
    CHECK(!SetErrorInfo(0,error) && error->v->base.release(error)==1);
    return 0;
}
static D contents(Info* error) {
    Id id;
    CHECK(!error->v->guid(error,&id) && same_id(&id,&service_id));
    W *a=0,*b=0,*path=0,*label=0;
    CHECK(!error->v->description(error,&a) && a && text_equal(a,description));
    CHECK(SysStringLen(a)==sizeof(description)/2-1);
    a[0]='Z';
    CHECK(!error->v->description(error,&b) && b!=a && text_equal(b,description));
    CHECK(!error->v->help_file(error,&path) && path && text_equal(path,help));
    CHECK(!error->v->source(error,&label) && label && text_equal(label,source));
    D code=0;
    CHECK(!error->v->context(error,&code) && code==0x88aa1234u);
    SysFreeString(a); SysFreeString(b); SysFreeString(path); SysFreeString(label);
    H same=0,one=0,two=0;
    CHECK(!error->v->base.query(error,&writer_id,&same) && same);
    Builder* builder=same;
    CHECK(!builder->v->base.query(builder,&iunknown,&one));
    CHECK(!error->v->base.query(error,&iunknown,&two) && one==two);
    CHECK(((Unknown*)one)->v->release(one)==3 && ((Unknown*)two)->v->release(two)==2);
    CHECK(builder->v->base.release(builder)==1);
    CHECK(error->v->base.query(error,&absent_id,&same)==NO_INTERFACE && !same);
    CHECK(FAILED(error->v->description(error,0)) && FAILED(error->v->description(error,(W**)1)));
    return 0;
}

static D refs=1,retains,releases,watch,failures;
static H revoke;
static D retain(H self) {
    ++retains;
    return ++refs;
}
static D release(H self) {
    ++releases;
    if (watch) {
        Info* current=(Info*)1;
        if (watch==2) {
            D value=0;
            if (GetErrorInfo(0,&current) || !current || current->v->context(current,&value) ||
                value!=0x10203040u || SetErrorInfo(0,current)) failures=3;
            else current->v->base.release(current);
        } else if (GetErrorInfo(0,&current)!=1 || current) failures=1;
    }
    return --refs;
}
static D query(H self,IdRef iid,H* out) {
    *out=0;
    if (!same_id(iid,&iunknown) && !same_id(iid,&reader_id)) return NO_INTERFACE;
    *out=self;
    retain(self);
    return 0;
}
static D external_label(H self,W** value) {
    *value=SysAllocStringLen(L"Foreign",7);
    return *value ? 0 : 0x8007000eu;
}
static D external_context(H self,D* value) {
    Info* empty=(Info*)1;
    if (GetErrorInfo(0,&empty)!=1 || empty) failures=4;
    *value=77;
    if (revoke) {
        D prior;
        if (!VirtualProtect(revoke,4096,1,&prior)) failures=6;
        revoke=0;
    }
    return 0;
}
static D unsupported(H self,W** value) { return 0x80004001u; }
static const InfoV table={
    .base={query,retain,release},.source=external_label,.description=external_label,
    .help_file=unsupported,.context=external_context
};
static Info external={&table};

static D ordinals(H ole) {
    typedef D (*Make)(Builder**);
    typedef D (*Take)(D,Info**);
    typedef D (*Put)(D,Info*);
    Make create=(Make)GetProcAddress(ole,(const char*)202);
    Take get=(Take)GetProcAddress(ole,(const char*)200);
    Put set=(Put)GetProcAddress(ole,(const char*)201);
    Builder* builder=0;
    Info* value=0;
    CHECK(create && get && set && !create(&builder) && builder);
    CHECK(!builder->v->context(builder,0x10203040u));
    CHECK(!builder->v->base.query(builder,&reader_id,(H*)&value) && value);
    CHECK(builder->v->base.release(builder)==1);
    CHECK(!set(0,&external) && refs==2);
    watch=2;
    CHECK(!set(0,value) && refs==1 && releases==4 && !failures);
    watch=1;
    CHECK(!set(0,value) && value->v->base.release(value)==1);
    Info* returned=0;
    CHECK(!get(0,&returned) && returned==value && !returned->v->base.release(returned));
    CHECK(get(0,&returned)==1 && !returned);
    return 0;
}
static D worker(H ignored) {
    Info* current=(Info*)1;
    CHECK(GetErrorInfo(0,&current)==1 && !current);
    CHECK(!publish() && !GetErrorInfo(0,&current) && current && !contents(current));
    CHECK(!current->v->base.release(current));
    // The guest TLS teardown must call Release while a guest stack is live.
    CHECK(!SetErrorInfo(0,&external) && refs==2);
    return 0;
}

static D failing(H self) {
    if (publish()) failures=2;
    return 0x8004a321u;
}
static D plain(H self) { return 0x80070005u; }
static D success(H self) { return 0; }
static D other(H self) {
    if (SetErrorInfo(0,&external)) failures=5;
    return 0x80004005u;
}
static D (*const methods[])(H)={failing,plain,success,other};
static D automaton(void) {
    static MethodData records[]={
        {L"Fail",0,10,0,4,0,1,25},
        {L"Plain",0,11,1,4,0,1,25},
        {L"Success",0,12,2,4,0,1,25},
        {L"Other",0,13,3,4,0,1,25}
    };
    InterfaceData metadata={records,4};
    TypeInfo* info=0;
    CHECK(!CreateDispTypeInfo(&metadata,0x409,&info));
    Params args={0};
    Exception detail={0};
    const void* object=methods;
    CHECK(DispInvoke(&object,info,10,1,&args,0,&detail,0)==EXCEPTION);
    CHECK(!detail.code && !detail.reserved && detail.status==0x8004a321u);
    CHECK(detail.source && text_equal(detail.source,source) && detail.description && text_equal(detail.description,description));
    CHECK(detail.help_file && text_equal(detail.help_file,help) && detail.help_context==0x88aa1234u);
    CHECK(!detail.reserved_pointer && !detail.deferred);
    D n;
    CHECK(WriteFile(GetStdHandle(-11),detail.description,sizeof(description),&n,0) && n==sizeof(description));
    SysFreeString(detail.source); SysFreeString(detail.description); SysFreeString(detail.help_file);
    Info* error=(Info*)1;
    CHECK(GetErrorInfo(0,&error)==1 && !error);
    CHECK(!publish()); // a previous unrelated thread error
    CHECK(DispInvoke(&object,info,11,1,&args,0,&detail,0)==EXCEPTION);
    CHECK(!detail.source && !detail.description && !detail.help_file && !detail.help_context && detail.status==0x80070005u);
    CHECK(!GetErrorInfo(0,&error) && error && !contents(error) && !error->v->base.release(error));
    CHECK(DispInvoke(&object,info,11,1,&args,0,0,0)==0x80070005u);
    CHECK(!DispInvoke(&object,info,12,1,&args,0,0,0));
    CHECK(DispInvoke(&object,info,13,1,&args,0,&detail,0)==EXCEPTION);
    CHECK(detail.source && text_equal(detail.source,L"Foreign") && detail.source!=detail.description);
    CHECK(detail.description && text_equal(detail.description,L"Foreign") && detail.help_context==77);
    CHECK(!detail.help_file && detail.status==0x80004005u && refs==1 && releases==5);
    SysFreeString(detail.source); SysFreeString(detail.description);
    // Revoke the output from inside the final getter, after two independent
    // BSTRs have been allocated. The external object still gets one Release.
    H page=VirtualAlloc(0,4096,0x3000,4);
    revoke=page;
    CHECK(page && DispInvoke(&object,info,13,1,&args,0,page,0)==BAD_POINTER);
    CHECK(!revoke && refs==1 && releases==6 && VirtualFree(page,0,0x8000));
    CHECK(GetErrorInfo(0,&error)==1 && !error);
    CHECK(DispInvoke(&object,info,10,1,&args,0,(Exception*)1,0)==BAD_POINTER);
    CHECK(!GetErrorInfo(0,&error) && error && !contents(error) && !error->v->base.release(error));
    CHECK(!info->v->base.release(info));
    return 0;
}

D entry(void) {
    H ole=GetModuleHandleW(L"oleaut32.dll");
    CHECK(ole && GetProcAddress(ole,"CreateErrorInfo"));
    CHECK(GetProcAddress(ole,"GetErrorInfo")==GetProcAddress(ole,(const char*)200));
    CHECK(GetProcAddress(ole,"SetErrorInfo")==GetProcAddress(ole,(const char*)201));
    CHECK(GetProcAddress(ole,"CreateErrorInfo")==GetProcAddress(ole,(const char*)202));
    CHECK(!GetProcAddress(ole,"AUTO.Error.3"));
    Info* value=(Info*)1;
    CHECK(GetErrorInfo(0,&value)==1 && !value);
    CHECK(FAILED(CreateErrorInfo(0)) && FAILED(CreateErrorInfo((Builder**)1)));
    CHECK(FAILED(GetErrorInfo(0,0)) && FAILED(SetErrorInfo(1,&external)) && refs==1);
    CHECK(!SetErrorInfo(0,&external) && refs==2 && retains==1);
    CHECK(FAILED(SetErrorInfo(0,(Info*)1)) && refs==2 && !releases);
    CHECK(FAILED(GetErrorInfo(1,&value)) && FAILED(GetErrorInfo(0,(Info**)1)) && refs==2);
    CHECK(!GetErrorInfo(0,&value) && value==&external && refs==2 && !releases);
    CHECK(value->v->base.release(value)==1);
    watch=1;
    CHECK(!SetErrorInfo(0,&external) && !SetErrorInfo(0,0) && refs==1 && releases==2 && !failures);
    CHECK(!publish());
    H t=CreateThread(0,0,worker,0,0,0); D code;
    CHECK(t && WaitForSingleObject(t,5000)==0 && GetExitCodeThread(t,&code) && !code && CloseHandle(t));
    CHECK(refs==1 && retains==3 && releases==3 && !failures);
    CHECK(!GetErrorInfo(0,&value) && value && !contents(value));
    CHECK(!value->v->base.release(value) && GetErrorInfo(0,&value)==1 && !value);
    D check=ordinals(ole);
    if (check) return check;
    D result=automaton();
    CHECK(!failures);
    return result;
}
