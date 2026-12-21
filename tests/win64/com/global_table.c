// Process-local COM interfaces, declared from their public Win64 ABI.
#include "activation.h"

typedef struct Global Global;
typedef struct {
    D (*query)(H,IdRef,H*);
    D (*retain)(H);
    D (*release)(H);
    D (*put)(Global*,H,IdRef,D*);
    D (*revoke)(Global*,D);
    D (*get)(Global*,D,IdRef,H*);
} GitV;
struct Global { const GitV* v; };
_Static_assert(sizeof(GitV)==48 && __builtin_offsetof(GitV,put)==24,"IGlobalInterfaceTable slots");
static const Id table_class={0x323,0,0,{0xc0,0,0,0,0,0,0,0x46}};
static const Id table_id={0x146,0,0,{0xc0,0,0,0,0,0,0,0x46}};
static const Id agile_id={0x94ea2b94,0xe9cc,0x49e0,{0xc0,0xff,0xee,0x64,0xca,0x8f,0x5b,0x90}};

API H GetModuleHandleW(const W*);
API H GetProcAddress(H,const char*);
API H CreateThread(H,U,D(*)(H),H,D,D*);
API D WaitForSingleObject(H,D);
API int GetExitCodeThread(H,D*);
API int CloseHandle(H);
API H CreateEventW(H,int,int,const W*);
API int SetEvent(H);
API H VirtualAlloc(H,U,D,D);
API int VirtualProtect(H,U,D,D*);
API int VirtualFree(H,U,D);
API H GetStdHandle(D);
API int WriteFile(H,const void*,D,D*,H);

#define CHECK(expr) do { if (!(expr)) return __LINE__; } while(0)
#define INVALID 0x80070057u
#define NOT_INITIALIZED 0x800401f0u
#define WRONG_THREAD 0x8001010eu

typedef struct { const SampleTable* v; volatile D refs; D agile; D seed; } Object;
static Global* table;
static D local_cookie,duplicate,shared_cookie,worker_cookie;
static H entered,proceed,protected_page;
static D revoke_self,observed,error;
static D retain(H self) { return ++((Object*)self)->refs; }
static D release(H self) { return --((Object*)self)->refs; }
static D query(H self,IdRef id,H* out) {
    Object* object=self;
    *out=0;
    if (!same_id(id,&iunknown) && !same_id(id,&service_id) &&
        !(object->agile && same_id(id,&agile_id))) return NO_INTERFACE;
    if (same_id(id,&service_id)) {
        if (revoke_self) {
            D cookie=revoke_self;
            revoke_self=0;
            if (table->v->revoke(table,cookie) || object->refs!=2) error=1;
        }
        if (protected_page) {
            D old;
            if (!VirtualProtect(protected_page,4096,1,&old)) error=2;
            protected_page=0;
        }
        if (entered && object->agile && (!SetEvent(entered) || WaitForSingleObject(proceed,5000))) error=3;
    }
    retain(self);
    *out=self;
    return 0;
}
static D compute(H self,D input) { return input*31+((Object*)self)->seed; }
static const SampleTable sample={query,retain,release,compute};
static Object local={&sample,1,0,7},shared={&sample,1,1,19},orphan={&sample,1,0,29};

static D foreign(H ignored) {
    H value=(H)1;
    CHECK(table->v->get(table,shared_cookie,&service_id,&value)==NOT_INITIALIZED && !value);
    CHECK(!CoInitializeEx(0,0));
    Global* other=0;
    CHECK(!CoCreateInstance(&table_class,0,1,&table_id,(H*)&other) && other);
    const GitV* v=other->v;
    CHECK(v->get(other,local_cookie,&service_id,&value)==WRONG_THREAD && !value);
    // Revocation is process-wide. The creating STA must release this raw
    // object locally, never by a callback on an unrelated worker.
    CHECK(!v->revoke(other,duplicate));
    CHECK(!v->get(other,shared_cookie,&service_id,&value) && value==&shared);
    observed=((Object*)value)->v->compute(value,13);
    CHECK(release(value)==2);
    CHECK(!v->put(other,&orphan,&service_id,&worker_cookie) && orphan.refs==2);
    v->release(other);
    // Leave COM initialized. The thread exit path owns this last MTA entry.
    return 0;
}
static D acquire(H arg) {
    H value=0;
    CHECK(!CoInitializeEx(0,0));
    CHECK(!table->v->get(table,shared_cookie,&service_id,&value) && value==arg);
    CHECK(release(value)==(arg==&shared ? 1u : 2u));
    CoUninitialize();
    return 0;
}
static int join(H thread) {
    D status=1;
    return thread && !WaitForSingleObject(thread,10000) &&
           GetExitCodeThread(thread,&status) && !status && CloseHandle(thread);
}

D entry(void) {
    CHECK(!CoInitializeEx(0,2));
    H ole=GetModuleHandleW(L"ole32.dll");
    CHECK(ole && !GetProcAddress(ole,"COM.GIT.4"));
    CHECK(!CoCreateInstance(&table_class,0,1,&table_id,(H*)&table) && table);
    const GitV* v=table->v;
    H value=0;
    CHECK(!v->query(table,&iunknown,&value) && value==table && v->release(table)==1);
    CHECK(v->query(table,&unknown_id,&value)==NO_INTERFACE && !value);
    CHECK(v->get(table,0,&service_id,&value)==INVALID && !value && v->revoke(table,0)==INVALID);
    local_cookie=42;
    CHECK(v->put(table,&local,&unknown_id,&local_cookie)==NO_INTERFACE && !local_cookie && local.refs==1);
    H page=VirtualAlloc(0,4096,0x3000,4);
    CHECK(page);
    protected_page=page;
    CHECK(v->put(table,&local,&service_id,page)==BAD_POINTER && local.refs==1 && !error);
    CHECK(VirtualFree(page,0,0x8000));
    CHECK(!v->put(table,&local,&service_id,&local_cookie) && local_cookie && local.refs==2);
    CHECK(!v->put(table,&local,&service_id,&duplicate) && duplicate && duplicate!=local_cookie && local.refs==3);
    CHECK(!v->put(table,&shared,&service_id,&shared_cookie) && shared_cookie && shared.refs==2);
    CHECK(v->get(table,local_cookie,&unknown_id,&value)==NO_INTERFACE && !value && local.refs==3);
    CHECK(!v->get(table,local_cookie,&iunknown,&value) && value==&local && release(value)==3);
    CHECK(join(CreateThread(0,0,foreign,0,0,0)));
    CHECK(observed==422 && orphan.refs==1 && worker_cookie);
    CHECK(v->get(table,worker_cookie,&service_id,&value)==INVALID && !value);
    CHECK(v->revoke(table,duplicate)==INVALID && local.refs==2);
    revoke_self=local_cookie;
    CHECK(!v->get(table,local_cookie,&service_id,&value) && value==&local && !revoke_self && !error);
    CHECK(release(value)==1 && v->revoke(table,local_cookie)==INVALID);

    // Revoke while QueryInterface is executing. Its borrowed reference
    // must keep the original interface valid even after the cookie vanishes.
    entered=CreateEventW(0,1,0,0);
    proceed=CreateEventW(0,1,0,0);
    CHECK(entered && proceed);
    H worker=CreateThread(0,0,acquire,&shared,0,0);
    CHECK(worker && !WaitForSingleObject(entered,5000));
    CHECK(!v->revoke(table,shared_cookie) && shared.refs==2);
    CHECK(SetEvent(proceed) && join(worker) && shared.refs==1 && !error);
    CHECK(CloseHandle(entered) && CloseHandle(proceed));
    entered=0;

    // Cookies belong to an apartment, not to the temporary table pointer.
    CHECK(!v->put(table,&local,&service_id,&local_cookie) && local.refs==2);
    CHECK(!v->release(table));
    CHECK(!CoCreateInstance(&table_class,0,1,&table_id,(H*)&table) && table);
    v=table->v;
    CHECK(!v->get(table,local_cookie,&service_id,&value) && release(value)==2);
    CoUninitialize();
    CHECK(local.refs==1);
    CHECK(!CoInitializeEx(0,0));
    CHECK(v->get(table,local_cookie,&service_id,&value)==INVALID && !value);
    CHECK(!v->put(table,&local,&service_id,&shared_cookie) && local.refs==2);
    CHECK(join(CreateThread(0,0,acquire,&local,0,0)) && local.refs==2);
    CHECK(!v->revoke(table,shared_cookie) && local.refs==1);
    CHECK(!v->release(table));
    CoUninitialize();
    D bytes=0;
    CHECK(WriteFile(GetStdHandle(-11),&observed,4,&bytes,0) && bytes==4);
    return 0;
}
