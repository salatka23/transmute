#include "stream.h"

typedef struct Marshaler Marshaler;
typedef struct Identity Identity;
typedef struct {
    D (*query)(H,IdRef,H*);
    D (*retain)(H);
    D (*release)(H);
} IdentityV;
struct Identity { const IdentityV *v; };
typedef struct {
    D (*query)(H,IdRef,H*);
    D (*retain)(H);
    D (*release)(H);
    D (*class_id)(H,IdRef,H,D,H,D,Id*);
    D (*size)(H,IdRef,H,D,H,D,D*);
    D (*marshal)(H,Stream*,IdRef,H,D,H,D);
    D (*unmarshal)(H,Stream*,IdRef,H*);
    D (*cancel)(H,Stream*);
    D (*disconnect)(H,D);
} MarshalV;
struct Marshaler { const MarshalV* v; };
_Static_assert(sizeof(MarshalV)==72 && __builtin_offsetof(MarshalV,marshal)==40,"IMarshal ABI");
typedef struct { const SampleTable* v; D refs; Identity* inner; } Object;
static const Id marshal_id={3,0,0,{0xc0,0,0,0,0,0,0,0x46}};
static const Id free_class={0x33a,0,0,{0xc0,0,0,0,0,0,0,0x46}};

API H GetModuleHandleW(const W*);
API H GetProcAddress(H,const char*);
API H CreateThread(H,U,D(*)(H),H,D,D*);
API D WaitForSingleObject(H,D);
API int GetExitCodeThread(H,D*);
API int CloseHandle(H);

typedef D (*Create)(H,Identity**);
typedef D (*Send)(IdRef,H,Stream**);
typedef D (*Receive)(Stream*,IdRef,H*);
static Create create;
static Send send;
static Receive receive;
static D observed,queries;
static Stream* wire;
static D retain(H self) { return ++((Object*)self)->refs; }
static D release(H self) { return --((Object*)self)->refs; }
static D query(H self,IdRef id,H* out) {
    Object* obj=self;
    *out=0;
    if (same_id(id,&marshal_id)) {
        ++queries;
        return obj->inner->v->query(obj->inner,id,out);
    }
    if (!same_id(id,&iunknown) && !same_id(id,&service_id)) return NO_INTERFACE;
    *out=self;
    retain(self);
    return 0;
}
static D compute(H self,D value) { return value*601+41; }
static const SampleTable methods={query,retain,release,compute};
static Object object={&methods,1,0};

static D worker(H ignored) {
    CHECK(!CoInitializeEx(0,0));
    H value=0;
    CHECK(!receive(wire,&service_id,&value) && value==&object);
    observed=((Object*)value)->v->compute(value,11);
    CHECK(release(value)==2);
    CoUninitialize();
    return 0;
}
D entry(void) {
    H ole=GetModuleHandleW(L"ole32.dll");
    create=(Create)GetProcAddress(ole,"CoCreateFreeThreadedMarshaler");
    send=(Send)GetProcAddress(ole,"CoMarshalInterThreadInterfaceInStream");
    receive=(Receive)GetProcAddress(ole,"CoGetInterfaceAndReleaseStream");
    CHECK(create && send && receive);
    CHECK(!CoInitializeEx(0,2));
    CHECK(FAILED(create(&object,0)));
    CHECK(!create(&object,&object.inner) && object.inner && object.refs==1);
    Identity* inner=object.inner;
    H alias=0;
    CHECK(!inner->v->query(inner,&iunknown,&alias) && alias==inner);
    CHECK(inner->v->release(inner)==1 && object.refs==1);
    CHECK(inner->v->query(inner,&service_id,&alias)==NO_INTERFACE && !alias);
    Marshaler* adapter=0;
    CHECK(!query(&object,&marshal_id,(H*)&adapter) && adapter && object.refs==2);
    const MarshalV* v=adapter->v;
    CHECK(!v->query(adapter,&iunknown,&alias) && alias==&object && object.refs==3);
    CHECK(release(alias)==2);
    CHECK(v->retain(adapter)==3 && v->release(adapter)==2 && object.refs==2);
    CHECK(!v->query(adapter,&service_id,&alias) && alias==&object && release(alias)==2);
    Id clsid;
    D size;
    CHECK(!v->class_id(adapter,&service_id,&object,3,0,0,&clsid) && same_id(&clsid,&free_class));
    CHECK(!v->size(adapter,&service_id,&object,3,0,0,&size) && size && size<4096);
    CHECK(FAILED(v->class_id(adapter,&service_id,&object,0,0,0,&clsid)));
    CHECK(FAILED(v->size(adapter,&service_id,&object,3,(H)1,0,&size)));
    CHECK(FAILED(v->disconnect(adapter,1)));
    Stream* stream=0;
    CHECK(!CreateStreamOnHGlobal(0,1,&stream));
    CHECK(!v->marshal(adapter,stream,&service_id,&object,3,0,0) && object.refs==3);
    CHECK(!stream->v->seek(stream,0,0,0));
    CHECK(!v->unmarshal(adapter,stream,&service_id,&alias) && alias==&object && release(alias)==2);
    CHECK(!stream->v->seek(stream,0,0,0));
    CHECK(!v->marshal(adapter,stream,&service_id,&object,3,0,0) && object.refs==3);
    CHECK(!stream->v->seek(stream,0,0,0) && !v->cancel(adapter,stream) && object.refs==2);
    CHECK(!stream->v->release(stream));
    D before=queries;
    CHECK(!send(&service_id,&object,&wire) && wire && object.refs==3 && queries>before);
    H thread=CreateThread(0,0,worker,0,0,0);
    D status=1;
    CHECK(thread && !WaitForSingleObject(thread,10000) && GetExitCodeThread(thread,&status));
    CHECK(!status && CloseHandle(thread) && observed==6652 && object.refs==2);
    CHECK(!send(&service_id,&object,&wire) && object.refs==3);
    CHECK(!v->disconnect(adapter,0) && object.refs==2);
    CHECK(FAILED(receive(wire,&service_id,&alias)) && !alias);
    CHECK(v->release(adapter)==1 && object.refs==1);
    CHECK(!inner->v->release(inner));
    Identity* standalone=0;
    CHECK(!create(0,&standalone) && standalone);
    CHECK(!standalone->v->query(standalone,&marshal_id,(H*)&adapter) && adapter);
    CHECK(!adapter->v->query(adapter,&iunknown,&alias) && alias==standalone);
    CHECK(standalone->v->release(standalone)==2 && adapter->v->release(adapter)==1);
    CHECK(!standalone->v->release(standalone));
    CoUninitialize();
    D bytes=0;
    CHECK(WriteFile(GetStdHandle(-11),&observed,4,&bytes,0) && bytes==4);
    return 0;
}
