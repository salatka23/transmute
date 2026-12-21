#include "stream.h"

API H GetModuleHandleW(const W*);
API H GetProcAddress(H,const char*);
API H CreateThread(H,U,D(*)(H),H,D,D*);
API D WaitForSingleObject(H,D);
API int GetExitCodeThread(H,D*);
API int CloseHandle(H);
API H VirtualAlloc(H,U,D,D);
API int VirtualProtect(H,U,D,D*);
API int VirtualFree(H,U,D);

#define INPROC 3
#define STRONG 1
#define NOT_INITIALIZED 0x800401f0u
#define WRONG_THREAD 0x8001010eu
#define SHORT_WRITE 0x8003001du
#define SHORT_READ 0x8003001eu

typedef D (*Size)(D*,IdRef,H,D,H,D);
typedef D (*Marshal)(Stream*,IdRef,H,D,H,D);
typedef D (*Unmarshal)(Stream*,IdRef,H*);
typedef D (*Cancel)(Stream*);
typedef D (*Send)(IdRef,H,Stream**);
static Size measure;
static Marshal save;
static Unmarshal read,receive;
static Cancel cancel;
static Send send;
static const Id agile_id={0x94ea2b94,0xe9cc,0x49e0,{0xc0,0xff,0xee,0x64,0xca,0x8f,0x5b,0x90}};

typedef struct { const SampleTable* v; D refs,agile; } Object;
static D error,observed;
static Stream* revoke;
static H protect;
static D retain(H self) { return ++((Object*)self)->refs; }
static D release(H self) { return --((Object*)self)->refs; }
static D query(H self,IdRef id,H* out) {
    Object* object=self;
    *out=0;
    if (!same_id(id,&iunknown) && !same_id(id,&service_id) &&
        !(object->agile && same_id(id,&agile_id))) return NO_INTERFACE;
    if (same_id(id,&service_id)) {
        if (revoke) {
            Stream* clone=revoke;
            revoke=0;
            if (cancel(clone) || object->refs!=2) error=1;
        }
        if (protect) {
            D old;
            if (!VirtualProtect(protect,4096,1,&old)) error=2;
            protect=0;
        }
    }
    retain(self);
    *out=self;
    return 0;
}
static D compute(H self,D value) { return value*47+37; }
static const SampleTable methods={query,retain,release,compute};
static Object agile={&methods,1,1},local={&methods,1,0};
static Stream *wire,*private_wire,*cancellation;

static D worker(H ignored) {
    H value=(H)1;
    CHECK(!CoInitializeEx(0,0));
    CHECK(receive(private_wire,&service_id,&value)==WRONG_THREAD && !value);
    CHECK(cancel(cancellation)==WRONG_THREAD);
    CHECK(!receive(wire,&service_id,&value) && value==&agile);
    observed=((Object*)value)->v->compute(value,17);
    CHECK(release(value)==1);
    CoUninitialize();
    return 0;
}
typedef struct { const StreamTable* v; D calls; } Failing;
static D short_write(H self,const void* bytes,D length,D* written) {
    if (!length || !written || !bytes || agile.refs!=2) error=3;
    ++((Failing*)self)->calls;
    *written=length-1;
    return 0;
}
static const StreamTable sink={0,0,0,0,short_write};
static int at_start(Stream* stream) { return !stream->v->seek(stream,0,0,0); }

D entry(void) {
    H ole=GetModuleHandleW(L"ole32.dll"),kernel=GetModuleHandleW(L"kernel32.dll");
    measure=(Size)GetProcAddress(ole,"CoGetMarshalSizeMax");
    save=(Marshal)GetProcAddress(ole,"CoMarshalInterface");
    read=(Unmarshal)GetProcAddress(ole,"CoUnmarshalInterface");
    cancel=(Cancel)GetProcAddress(ole,"CoReleaseMarshalData");
    send=(Send)GetProcAddress(ole,"CoMarshalInterThreadInterfaceInStream");
    receive=(Unmarshal)GetProcAddress(ole,"CoGetInterfaceAndReleaseStream");
    CHECK(ole && kernel && measure && save && read && cancel && send && receive);
    CHECK(!GetProcAddress(kernel,"CoMarshalInterface"));
    Stream* stream=(Stream*)1;
    CHECK(send(&service_id,&agile,&stream)==NOT_INITIALIZED && !stream && agile.refs==1);
    CHECK(!CoInitializeEx(0,2));
    D size=0;
    CHECK(!measure(&size,&service_id,&agile,INPROC,0,0) && size && size<4096 && agile.refs==1);
    CHECK(FAILED(measure(&size,&service_id,&agile,INPROC,(H)1,0)) && agile.refs==1);
    CHECK(FAILED(send(&unknown_id,&agile,&stream)) && !stream && agile.refs==1);
    CHECK(send(&service_id,&agile,(Stream**)1)==BAD_POINTER && agile.refs==1);
    H page=VirtualAlloc(0,4096,0x3000,4);
    CHECK(page);
    protect=page;
    CHECK(send(&service_id,&agile,page)==BAD_POINTER && agile.refs==1 && !error);
    CHECK(VirtualFree(page,0,0x8000));
    Failing failed={&sink,0};
    CHECK(save((Stream*)&failed,&service_id,&agile,INPROC,0,0)==SHORT_WRITE && failed.calls==1);
    CHECK(!error && agile.refs==1);
    CHECK(!CreateStreamOnHGlobal(0,1,&stream));
    H value=0;
    CHECK(read(stream,&service_id,&value)==SHORT_READ && !value);
    CHECK(FAILED(save(stream,&service_id,&agile,0,0,0)) && agile.refs==1);
    CHECK(FAILED(save(stream,&service_id,&agile,INPROC,0,2)) && agile.refs==1);
    CHECK(!measure(&size,&service_id,&agile,INPROC,0,0));
    const D marker=0x4aabbccd;
    D count;
    CHECK(!stream->v->write(stream,&marker,4,&count) && count==4);
    CHECK(!save(stream,&service_id,&agile,INPROC,0,0) && agile.refs==2);
    U end;
    CHECK(!stream->v->seek(stream,0,1,&end) && end>4 && end<=size+4);
    CHECK(!stream->v->seek(stream,4,0,0));
    CHECK(!read(stream,&iunknown,&value) && value==&agile && release(value)==1);
    CHECK(!stream->v->seek(stream,4,0,0) && FAILED(read(stream,&service_id,&value)) && !value);
    CHECK(!stream->v->release(stream));

    // TABLESTRONG survives repeated reads. Cancel from inside QueryInterface
    // tests reference pinning and lock-free guest reentry.
    CHECK(!CreateStreamOnHGlobal(0,1,&stream));
    CHECK(!save(stream,&service_id,&local,INPROC,0,STRONG) && local.refs==2);
    CHECK(at_start(stream) && !read(stream,&service_id,&value) && release(value)==2);
    CHECK(at_start(stream) && !stream->v->clone(stream,&revoke));
    Stream* copy=revoke;
    CHECK(!read(stream,&service_id,&value) && !revoke && !error && release(value)==1);
    CHECK(!copy->v->release(copy));
    CHECK(at_start(stream) && FAILED(cancel(stream)) && !stream->v->release(stream));

    // A canceled one-shot packet may never be consumed through another
    // stream clone. The convenience receiver releases its input on failure.
    CHECK(!send(&service_id,&local,&stream) && local.refs==2);
    CHECK(!stream->v->clone(stream,&copy));
    CHECK(!cancel(stream) && local.refs==1 && !stream->v->release(stream));
    CHECK(copy->v->retain(copy)==2);
    CHECK(FAILED(receive(copy,&service_id,&value)) && !value && !copy->v->release(copy));
    CHECK(!send(&service_id,&agile,&stream) && agile.refs==2);
    CHECK(stream->v->retain(stream)==2);
    CHECK(receive(stream,&unknown_id,&value)==NO_INTERFACE && !value && agile.refs==1);
    CHECK(!stream->v->release(stream));

    CHECK(!send(&service_id,&local,&private_wire) && local.refs==2);
    CHECK(!private_wire->v->clone(private_wire,&cancellation));
    CHECK(!send(&service_id,&agile,&wire) && agile.refs==2);
    H thread=CreateThread(0,0,worker,0,0,0);
    D status=1;
    CHECK(thread && !WaitForSingleObject(thread,10000) && GetExitCodeThread(thread,&status));
    CHECK(!status && CloseHandle(thread) && observed==836 && agile.refs==1 && local.refs==2);
    CHECK(at_start(cancellation) && !cancel(cancellation) && local.refs==1);
    CHECK(!cancellation->v->release(cancellation));

    // A corrupted opaque packet cannot select any object. The sender
    // retains responsibility for any unconsumed packet on apartment exit.
    CHECK(!send(&service_id,&local,&stream) && local.refs==2);
    CHECK(!stream->v->write(stream,&marker,4,&count) && count==4 && at_start(stream));
    CHECK(FAILED(receive(stream,&service_id,&value)) && !value && local.refs==2);
    CoUninitialize();
    CHECK(local.refs==1 && !error);
    CHECK(WriteFile(GetStdHandle(-11),&observed,4,&count,0) && count==4);
    return 0;
}
