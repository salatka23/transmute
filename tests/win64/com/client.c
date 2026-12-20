#include "activation.h"

API D RegCreateKeyExW(H,const W*,D,W*,D,D,H,H*,D*);
API D RegSetValueExW(H,const W*,D,D,const void*,D);
API D RegCloseKey(H);
API H GetModuleHandleW(const W*);
API H GetProcAddress(H,const char*);
API H GetStdHandle(D);
API int WriteFile(H,const void*,D,D*,H);
API H CreateThread(H,U,D(*)(H),H,D,D*);
API D WaitForSingleObject(H,D);
API int GetExitCodeThread(H,D*);
API int CloseHandle(H);
API H VirtualAlloc(H,U,D,D);
API int VirtualProtect(H,U,D,D*);
API int VirtualFree(H,U,D);

#define CHECK(expr) do { if (!(expr)) return __LINE__; } while(0)
#define OUTER L"{630B3211-F986-4432-A165-AAC01E6502E8}"
#define INNER L"{630B3212-F986-4432-A165-AAC01E6502E8}"
#define ABSENT L"{630B3214-F986-4432-A165-AAC01E6502E8}"
#define REJECTED L"{630B3215-F986-4432-A165-AAC01E6502E8}"
#define CLASSES L"Software\\Classes\\"
#define PROGID L"Transmute.Counter.1"
#define SERVER L"C:\\Com\\counter.dll"
static int same(const W* a,const W* b) {
    for (;*a && *a==*b;++a,++b) {}
    return *a==*b;
}
static int put(const W* key,const W* name,const W* value) {
    D bytes=2;
    for (D i=0;value[i];++i) bytes+=2;
    H handle=0;
    if (RegCreateKeyExW((H)0xffffffff80000001ULL,key,0,0,0,0x2001f,0,&handle,0)) return 0;
    D status=RegSetValueExW(handle,name,0,1,value,bytes);
    return !RegCloseKey(handle) && !status;
}
#define REGISTER(id,path) \
    CHECK(put(CLASSES L"CLSID\\" id L"\\InprocServer32",0,path)); \
    CHECK(put(CLASSES L"CLSID\\" id L"\\InprocServer32",L"ThreadingModel",L"Both"))

static D worker(H ignored) {
    (void)ignored;
    D type,qualifier;
    H result=(H)123;
    CHECK(CoGetClassObject(&inner_id,1,0,&ifactory,&result)==NO_INIT && !result);
    CHECK(!CoInitializeEx(0,0) && !CoGetApartmentType(&type,&qualifier) && type==1);
    CHECK(!CoCreateInstance(&inner_id,0,1,&service_id,&result));
    Sample* sample=result;
    CHECK(sample->v->compute(sample,14)==43 && sample->v->release(sample)==0);
    CoUninitialize();
    return 0;
}

D entry(void) {
    H result=(H)123;
    CHECK(CoCreateInstance(&outer_id,0,1,&service_id,&result)==NO_INIT && !result);
    CHECK(!CoInitializeEx(0,2) && CoInitializeEx(0,2)==1 && CoInitializeEx(0,0)==0x80010106u);
    CoUninitialize();
    D type,qualifier;
    CHECK(!CoGetApartmentType(&type,&qualifier) && type==3);
    Id clsid;
    W* text=0;
    D fresh=ProgIDFromCLSID(&outer_id,&text)==NO_REGISTRATION;
    if (fresh) {
        CHECK(!text);
        CHECK(CoCreateInstance(&outer_id,0,1,&service_id,&result)==NO_REGISTRATION && !result);
        REGISTER(OUTER,SERVER);
        REGISTER(INNER,SERVER);
        REGISTER(ABSENT,L"C:\\Com\\missing.dll");
        REGISTER(REJECTED,SERVER);
        CHECK(put(CLASSES PROGID L"\\CLSID",0,OUTER));
        CHECK(put(CLASSES L"CLSID\\" OUTER L"\\ProgID",0,PROGID));
    } else {
        CHECK(text && same(text,PROGID));
        CoTaskMemFree(text);
    }
    CHECK(!CLSIDFromProgID(L"TRANSMUTE.counter.1",&clsid) && same_id(&clsid,&outer_id));
    CHECK(!CLSIDFromProgIDEx(PROGID,&clsid) && same_id(&clsid,&outer_id));
    CHECK(!CLSIDFromString(PROGID,&clsid) && same_id(&clsid,&outer_id));
    CHECK(!ProgIDFromCLSID(&outer_id,&text) && same(text,PROGID));
    CoTaskMemFree(text);
    CHECK(CLSIDFromProgIDEx(L"Unknown.Component.1",&clsid)==CLASS_STRING);
    CHECK(CoGetClassObject(&missing_id,1,0,&ifactory,&result)==NO_REGISTRATION && !result);
    CHECK(CoGetClassObject(&outer_id,4,0,&ifactory,&result)==NO_REGISTRATION && !result);
    CHECK(CoCreateInstance(&absent_id,0,1,&service_id,&result)==0x800401f8 && !result);
    CHECK(CoGetClassObject(&rejected_id,1,0,&ifactory,&result)==NO_CLASS && !result);
    CHECK(CoGetClassObject(&outer_id,1,0,&unknown_id,&result)==NO_INTERFACE && !result);
    CHECK(CoCreateInstance(&outer_id,0,1,&service_id,0)==BAD_POINTER);
    CHECK(!CoGetClassObject(&outer_id,1,0,&ifactory,&result));
    Factory* factory=result;
    CHECK(factory && factory->v->retain(factory)==2 && factory->v->release(factory)==1);
    H same_factory=0;
    CHECK(!factory->v->query(factory,&iunknown,&same_factory) && same_factory==factory);
    CHECK(factory->v->release(same_factory)==1 && !factory->v->lock(factory,1));
    H dll=GetModuleHandleW(L"counter.dll");
    void (*revoke)(H)=(void*)GetProcAddress(dll,"RevokeOutput");
    D (*live)(void)=(void*)GetProcAddress(dll,"LiveObjects");
    H page=VirtualAlloc(0,4096,0x3000,4);
    CHECK(revoke && live && !live() && page);
    // The guest can revoke the caller's result page inside CreateInstance.
    // The callee's new interface must be released if publication fails.
    revoke(page);
    CHECK(CoCreateInstance(&outer_id,0,1,&service_id,page)==BAD_POINTER && !live());
    CHECK(CoGetClassObject(&outer_id,1,0,&ifactory,page)==BAD_POINTER);
    D previous;
    CHECK(VirtualProtect(page,4096,4,&previous) && previous==1 && !*(H*)page);
    CHECK(VirtualFree(page,0,0x8000));
    CHECK(CoCreateInstance(&outer_id,factory,1,&iunknown,&result)==NO_AGGREGATION && !result);
    CHECK(CoCreateInstance(&outer_id,0,1,&unknown_id,&result)==NO_INTERFACE && !result);
    CHECK(!CoCreateInstance(&outer_id,0,1,&service_id,&result));
    Sample* object=result;
    CHECK(object->v->compute(object,11)==71);
    CoFreeUnusedLibrariesEx(0,0);
    CHECK(GetModuleHandleW(L"counter.dll") && object->v->release(object)==0);

    Query list[3]={{&service_id,0,0},{&unknown_id,0,0},{&iunknown,0,0}};
    CHECK(CoCreateInstanceEx(&outer_id,0,1,0,3,list)==0x00080012);
    CHECK(!list[0].hr && list[0].object && list[1].hr==NO_INTERFACE && !list[1].object);
    CHECK(!list[2].hr && list[2].object==list[0].object);
    object=list[0].object;
    CHECK(object->v->compute(object,19)==111);
    CHECK(object->v->release(list[2].object)==1 && object->v->release(object)==0);
    list[1].hr=0;
    CHECK(CoCreateInstanceEx(&outer_id,0,1,0,1,list+1)==NO_INTERFACE && list[1].hr==NO_INTERFACE);
    CHECK(!live());
    Query both[2]={{&service_id,0,0},{&iunknown,0,0}};
    CHECK(!CoCreateInstanceEx(&inner_id,0,1,0,2,both));
    CHECK(!both[0].hr && !both[1].hr && both[0].object==both[1].object && live()==1);
    object=both[0].object;
    CHECK(object->v->release(object)==1 && !object->v->release(object) && !live());
    CHECK(CoCreateInstanceEx(&outer_id,0,1,0,0,both)==0x80070057);
    CHECK(CoCreateInstanceEx(&outer_id,0,1,0,2,both)==0x80070057 && !live());
    CHECK(!factory->v->release(factory));
    CoFreeUnusedLibraries();
    CHECK(GetModuleHandleW(L"counter.dll"));
    CHECK(!CoGetClassObject(&outer_id,1,0,&ifactory,&result));
    factory=result;
    CHECK(!factory->v->lock(factory,0) && !factory->v->release(factory));
    H thread=CreateThread(0,0,worker,0,0,0);
    D code;
    CHECK(thread && !WaitForSingleObject(thread,5000) && GetExitCodeThread(thread,&code) && !code);
    CHECK(CloseHandle(thread));
    CoFreeUnusedLibrariesEx(0,0);
    CHECK(GetModuleHandleW(L"counter.dll")); // activation during DllCanUnloadNow
    CoFreeUnusedLibrariesEx(~0u,0);
    CHECK(GetModuleHandleW(L"counter.dll")); // default MTA/neutral delay
    CoFreeUnusedLibrariesEx(0,0);
    CHECK(!GetModuleHandleW(L"counter.dll"));
    CoUninitialize();
    CHECK(CoCreateInstance(&outer_id,0,1,&service_id,&result)==NO_INIT && !result);
    H ole=GetModuleHandleW(L"ole32.dll");
    CHECK(ole && GetProcAddress(ole,"CoGetClassObject") && !GetProcAddress(GetModuleHandleW(L"kernel32.dll"),"CoGetClassObject"));
    const char* message=fresh ? "fresh: 71 111 43\n" : "saved: 71 111 43\n";
    D count;
    CHECK(WriteFile(GetStdHandle((D)-11),message,17,&count,0) && count==17);
    return 0;
}
