#include "activation.h"

API D CoRegisterClassObject(IdRef,H,D,D,D*);
API D CoRevokeClassObject(D);
API D CoSuspendClassObjects(void);
API D CoResumeClassObjects(void);
API D CoAddRefServerProcess(void);
API D CoReleaseServerProcess(void);
API H CreateThread(H,U,D(*)(H),H,D,D*);
API int GetExitCodeThread(H,D*);
API int CloseHandle(H);
API D WaitForSingleObject(H,D);
API H CreateEventW(H,int,int,const W*);
API int SetEvent(H);
API H VirtualAlloc(H,U,D,D);
API int VirtualProtect(H,U,D,D*);
API int VirtualFree(H,U,D);
API H GetStdHandle(D);
API int WriteFile(H,const void*,D,D*,H);

#define CHECK(expr) do { if (!(expr)) return __LINE__; } while(0)
#define INPROC 1
#define LOCAL 4
#define SINGLE 0
#define MULTIPLE 1
#define SEPARATE 2
#define SUSPENDED 4
#define AGILE 16

typedef struct { const FactoryTable* v; volatile D refs; } Local;
static D revoke_cookie,agile_cookie;
static H revoke_page;
static H entered,proceed;
static D retain(H self) {
    Local* f=self;
    D count=++f->refs;
    if (revoke_page) {
        D previous;
        VirtualProtect(revoke_page,4096,1,&previous);
        revoke_page=0;
    }
    return count;
}
static D release(H self) { return --((Local*)self)->refs; }
static D query(H self,IdRef iid,H *out) {
    *out=0;
    if (!same_id(iid,&iunknown) && !same_id(iid,&ifactory)) return NO_INTERFACE;
    if (revoke_cookie) {
        const D cookie=revoke_cookie;
        revoke_cookie=0;
        if (CoRevokeClassObject(cookie)) return 0x8000ffff;
    }
    if (entered && (!SetEvent(entered) || WaitForSingleObject(proceed,5000))) return 0x8000ffff;
    retain(self);
    *out=self;
    return 0;
}
static D create(H self,H outer,IdRef iid,H *out) {
    if (outer) return NO_AGGREGATION;
    // The local example is its own IUnknown. Nested QueryInterface must
    // retain the instance independently of COM's reference to its factory.
    if (!same_id(iid,&iunknown)) return NO_INTERFACE;
    return query(self,iid,out);
}
static D lock(H self,int on) {
    if (on) retain(self);
    else release(self);
    return 0;
}
static const FactoryTable table={query,retain,release,create,lock};
static Local first={&table,1},second={&table,1},worker_class={&table,1};

static D worker(H ignored) {
    (void)ignored;
    H value=0;
    CHECK(!CoInitializeEx(0,0));
    CHECK(!CoGetClassObject(&inner_id,INPROC,0,&ifactory,&value) && value==&first);
    release(value);
    CHECK(CoRevokeClassObject(agile_cookie)!=0);
    D cookie;
    CHECK(!CoRegisterClassObject(&missing_id,&worker_class,INPROC,MULTIPLE,&cookie));
    CHECK(worker_class.refs==2);
    // Deliberately omit CoUninitialize. Thread teardown must retire the
    // apartment's last class registration while callbacks are still valid.
    return 0;
}

static D acquire(H ignored) {
    (void)ignored;
    H value=0;
    CHECK(!CoInitializeEx(0,0));
    CHECK(!CoGetClassObject(&inner_id,INPROC,0,&ifactory,&value) && value==&first);
    CHECK(release(value)==1);
    CoUninitialize();
    return 0;
}

D entry(void) {
    H value=(H)123;
    D a=0,b=0;
    CHECK(CoRegisterClassObject(&outer_id,&first,LOCAL,MULTIPLE,&a)==NO_INIT && first.refs==1);
    CHECK(!CoInitializeEx(0,2));
    CHECK(CoRegisterClassObject(&outer_id,&first,LOCAL,3,&a)==0x80070057 && first.refs==1);
    H page=VirtualAlloc(0,4096,0x3000,4);
    CHECK(page);
    revoke_page=page;
    CHECK(CoRegisterClassObject(&outer_id,&first,LOCAL,MULTIPLE,page)==BAD_POINTER && first.refs==1);
    CHECK(VirtualFree(page,0,0x8000));
    CHECK(CoGetClassObject(&outer_id,LOCAL,0,&ifactory,&value)==NO_REGISTRATION && !value);

    CHECK(!CoRegisterClassObject(&outer_id,&first,LOCAL,MULTIPLE|SUSPENDED,&a) && a && first.refs==2);
    CHECK(CoGetClassObject(&outer_id,LOCAL,0,&ifactory,&value)==NO_REGISTRATION && !value);
    CHECK(!CoResumeClassObjects());
    CHECK(!CoGetClassObject(&outer_id,INPROC,0,&ifactory,&value) && value==&first && first.refs==3);
    CHECK(release(value)==2);
    CHECK(CoGetClassObject(&outer_id,LOCAL,0,&unknown_id,&value)==NO_INTERFACE && !value && first.refs==2);
    CHECK(!CoCreateInstance(&outer_id,0,LOCAL,&iunknown,&value) && value==&first && first.refs==3);
    CHECK(!CoRevokeClassObject(a) && first.refs==2);
    CHECK(CoRevokeClassObject(a)!=0 && first.refs==2 && release(value)==1);

    CHECK(!CoRegisterClassObject(&outer_id,&first,INPROC,MULTIPLE,&a));
    CHECK(!CoRegisterClassObject(&outer_id,&first,INPROC,MULTIPLE,&b));
    CHECK(a!=b && first.refs==3);
    CHECK(!CoRevokeClassObject(a) && first.refs==2);
    revoke_cookie=b;
    CHECK(!CoGetClassObject(&outer_id,INPROC,0,&ifactory,&value) && value==&first && !revoke_cookie);
    CHECK(first.refs==2 && release(value)==1);
    CHECK(CoGetClassObject(&outer_id,INPROC,0,&ifactory,&value)==NO_REGISTRATION && !value);

    CHECK(!CoRegisterClassObject(&outer_id,&first,LOCAL,SINGLE,&a));
    CHECK(!CoGetClassObject(&outer_id,LOCAL,0,&ifactory,&value) && value==&first);
    CHECK(release(value)==2);
    CHECK(CoGetClassObject(&outer_id,LOCAL,0,&ifactory,&value)==NO_REGISTRATION);
    CHECK(!CoRevokeClassObject(a) && first.refs==1);

    CHECK(!CoRegisterClassObject(&outer_id,&first,LOCAL,SEPARATE,&a));
    CHECK(!CoRegisterClassObject(&outer_id,&second,INPROC,MULTIPLE,&b));
    CHECK(!CoGetClassObject(&outer_id,INPROC,0,&ifactory,&value) && value==&second);
    release(value);
    CHECK(!CoGetClassObject(&outer_id,LOCAL,0,&ifactory,&value) && value==&first);
    release(value);
    CHECK(!CoSuspendClassObjects() && CoGetClassObject(&outer_id,LOCAL,0,&ifactory,&value)==NO_REGISTRATION);
    CHECK(!CoResumeClassObjects());
    CHECK(CoAddRefServerProcess()==1 && CoAddRefServerProcess()==2);
    CHECK(CoReleaseServerProcess()==1 && CoReleaseServerProcess()==0);
    CHECK(CoGetClassObject(&outer_id,LOCAL,0,&ifactory,&value)==NO_REGISTRATION);
    CHECK(!CoRevokeClassObject(a) && !CoRevokeClassObject(b));
    CHECK(first.refs==1 && second.refs==1 && !CoResumeClassObjects());

    CHECK(!CoRegisterClassObject(&inner_id,&first,INPROC,MULTIPLE|AGILE,&agile_cookie));
    H t=CreateThread(0,0,worker,0,0,0);
    D code;
    CHECK(t && WaitForSingleObject(t,5000)==0 && GetExitCodeThread(t,&code) && !code && CloseHandle(t));
    CHECK(worker_class.refs==1 && first.refs==2 && !CoRevokeClassObject(agile_cookie));
    // Revoke while an MTA client is inside the STA factory's agile QI.
    // New calls must fail, but COM's initial reference must remain alive.
    CHECK(!CoRegisterClassObject(&inner_id,&first,INPROC,MULTIPLE|AGILE,&agile_cookie));
    entered=CreateEventW(0,1,0,0);
    proceed=CreateEventW(0,1,0,0);
    CHECK(entered && proceed);
    t=CreateThread(0,0,acquire,0,0,0);
    CHECK(t && WaitForSingleObject(entered,5000)==0);
    CHECK(!CoRevokeClassObject(agile_cookie) && first.refs==2);
    CHECK(CoGetClassObject(&inner_id,INPROC,0,&ifactory,&value)==NO_REGISTRATION && !value);
    CHECK(SetEvent(proceed) && WaitForSingleObject(t,5000)==0 && GetExitCodeThread(t,&code) && !code);
    CHECK(CloseHandle(t) && CloseHandle(entered) && CloseHandle(proceed) && first.refs==1);
    entered=proceed=0;
    CHECK(!CoRegisterClassObject(&outer_id,&second,INPROC,MULTIPLE,&a));
    CoUninitialize();
    CHECK(first.refs==1 && second.refs==1);
    D written;
    static const char message[]="local factory refs 1 1 1\n";
    CHECK(WriteFile(GetStdHandle((D)-11),message,sizeof(message)-1,&written,0) && written==sizeof(message)-1);
    return 0;
}
