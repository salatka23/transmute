#include "activation.h"

typedef struct {
    D (*query)(H,IdRef,H*);
    D (*retain)(H);
    D (*release)(H);
    H (*alloc)(H,U);
    H (*reallocate)(H,H,U);
    void (*free)(H,H);
    U (*size)(H,H);
    int (*owns)(H,H);
    void (*minimize)(H);
} AllocatorTable;
typedef struct { const AllocatorTable* v; } Allocator;
static const Id imalloc={2,0,0,{0xc0,0,0,0,0,0,0,0x46}};
API D CoGetMalloc(D,Allocator**);
API H CoTaskMemRealloc(H,U);
API D StringFromCLSID(IdRef,W**);
API H CreateThread(H,U,D(*)(H),H,D,D*);
API D WaitForSingleObject(H,D);
API int GetExitCodeThread(H,D*);
API int CloseHandle(H);
API H GetProcessHeap(void);
API H HeapAlloc(H,D,U);
API U HeapSize(H,D,H);
API int HeapFree(H,D,H);
API H GetModuleHandleW(const W*);
API H GetProcAddress(H,const char*);
API H GetStdHandle(D);
API int WriteFile(H,const void*,D,D*,H);
#define CHECK(expr) do { if (!(expr)) return __LINE__; } while(0)
static B *shared;
static D worker(H input) {
    Allocator* a=0;
    CHECK(!CoGetMalloc(1,&a) && a && a->v->owns(a,input)==1);
    shared=a->v->reallocate(a,input,65573);
    CHECK(shared && shared[0]==0xab && shared[14]==0x11 && a->v->size(a,shared)>=65573);
    shared[65572]=0xea;
    a->v->release(a);
    return 0;
}
D entry(void) {
    Allocator* a=(Allocator*)123;
    CHECK(CoGetMalloc(0,&a)==0x80070057 && !a);
    CHECK(CoGetMalloc(1,0)!=0);
    CHECK(!CoGetMalloc(1,&a) && a && a->v);
    H object=0;
    CHECK(!a->v->query(a,&imalloc,&object) && object==a);
    CHECK(a->v->release(object)>0);
    CHECK(!a->v->query(a,&iunknown,&object) && object==a);
    a->v->release(object);
    CHECK(a->v->query(a,&unknown_id,&object)==NO_INTERFACE && !object);
    CHECK(a->v->query(a,&iunknown,0)==BAD_POINTER);
    CHECK(a->v->retain(a)>1 && a->v->release(a)>0);
    CHECK(a->v->owns(a,0)==-1 && a->v->size(a,0)==~0ull);
    a->v->free(a,0);
    B* empty=a->v->alloc(a,0);
    CHECK(empty && a->v->owns(a,empty)==1);
    CoTaskMemFree(empty);
    CHECK(!a->v->owns(a,empty));
    B* bytes=a->v->reallocate(a,0,15);
    CHECK(bytes && a->v->size(a,bytes)>=15);
    // Transmute safety check for a mismatched allocator.
    CHECK(!HeapFree(GetProcessHeap(),0,bytes) && a->v->owns(a,bytes)==1);
    CHECK(a->v->size(a,bytes+1)==~0ull);
    bytes[0]=0xab;
    bytes[14]=0x11;
    CHECK(!a->v->reallocate(a,bytes,~0ull) && a->v->owns(a,bytes)==1);
    CoTaskMemFree(0);
    a->v->minimize(a);
    CHECK(a->v->owns(a,bytes)==1 && bytes[0]==0xab);
    H t=CreateThread(0,0,worker,bytes,0,0);
    D code;
    CHECK(t && WaitForSingleObject(t,5000)==0 && GetExitCodeThread(t,&code) && !code && CloseHandle(t));
    CHECK(a->v->owns(a,shared)==1 && shared[65572]==0xea);
    bytes=CoTaskMemRealloc(shared,15);
    CHECK(bytes && bytes[0]==0xab && bytes[14]==0x11);
    CHECK(!a->v->reallocate(a,bytes,0) && !a->v->owns(a,bytes));

    H foreign=HeapAlloc(GetProcessHeap(),0,128);
    CHECK(foreign && !a->v->owns(a,foreign) && a->v->size(a,foreign)==~0ull);
    CHECK(!a->v->reallocate(a,foreign,256));
    CoTaskMemFree(foreign);
    const U capacity=HeapSize(GetProcessHeap(),0,foreign);
    CHECK(capacity>=128 && capacity!=~0ull);
    CHECK(HeapFree(GetProcessHeap(),0,foreign));
    W* clsid=0;
    CHECK(!StringFromCLSID(&outer_id,&clsid) && a->v->owns(a,clsid)==1);
    CHECK(a->v->size(a,clsid)>=78 && clsid[0]=='{' && !clsid[38]);
    a->v->free(a,clsid);
    a->v->minimize(a);
    B* owned=CoTaskMemAlloc(2);
    CHECK(owned && a->v->owns(a,owned)==1 && !a->v->owns(a,owned+1));
    owned[0]=0x5a;
    owned[1]=0x81;
    H output=GetStdHandle((D)-11);
    D written;
    CHECK(WriteFile(output,owned,2,&written,0) && written==2);
    a->v->free(a,owned);
    a->v->release(a);
    H library=GetModuleHandleW(L"ole32.dll");
    CHECK(library && GetProcAddress(library,"CoGetMalloc") && !GetProcAddress(library,"COM.Malloc.0"));
    return 0;
}
