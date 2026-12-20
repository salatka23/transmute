#include "stream.h"

API D CoRegisterClassObject(IdRef,H,D,D,D*);
API D CoRevokeClassObject(D);
API D ReadClassStm(Stream*,Id*);
API D WriteClassStm(Stream*,IdRef);
API D OleLoadFromStream(Stream*,IdRef,H*);
API D OleSaveToStream(H,Stream*);
API H VirtualAlloc(H,U,D,D);
API int VirtualProtect(H,U,D,D*);
API int VirtualFree(H,U,D);

static const Id persist_id={0x109,0,0,{0xc0,0,0,0,0,0,0,0x46}}, null_id={0};
static const D magic=0x31445354, value=0xfeda0246;
typedef struct {
    D (*query)(H,IdRef,H*);
    D (*retain)(H);
    D (*release)(H);
    D (*id)(H,Id*);
    D (*dirty)(H);
    D (*load)(H,Stream*);
    D (*save)(H,Stream*,int);
    D (*limit)(H,U*);
} PersistTable;
typedef struct {
    const PersistTable* v;
    D refs,value,dirty;
} Object;
static D factory_refs=1,created,destroyed,loads,saves,save_mode;
static H revoke_page;

static D retain(H self) { return ++((Object*)self)->refs; }
static D release(H self) {
    Object* obj=self;
    D remaining=--obj->refs;
    if (!remaining) { ++destroyed; CoTaskMemFree(obj); }
    return remaining;
}
static D query(H self,IdRef id,H* out) {
    *out=0;
    if (!same_id(id,&iunknown) && !same_id(id,&persist_id) && !same_id(id,&service_id))
        return NO_INTERFACE;
    *out=self;
    retain(self);
    if (revoke_page && same_id(id,&service_id)) {
        D previous;
        VirtualProtect(revoke_page,4096,1,&previous);
        revoke_page=0;
    }
    return 0;
}
static D get_id(H self,Id* out) {
    if (save_mode==1) return 0x80004005u;
    *out=outer_id;
    return 0;
}
static D dirty(H self) { return !((Object*)self)->dirty; }
static D load(H self,Stream* stream) {
    D payload[2],count=0;
    ++loads;
    if (stream->v->read(stream,payload,8,&count) || count!=8) return 0x8003001eu;
    if (payload[0]!=magic) return 0x800300fbu;
    ((Object*)self)->value=payload[1];
    return 0;
}
static D save(H self,Stream* stream,int clear) {
    Object* obj=self;
    ++saves;
    if (!clear || save_mode==2) return 0x80030103u;
    const D payload[2]={magic,obj->value};
    D count;
    if (stream->v->write(stream,payload,8,&count) || count!=8) return 0x8003001du;
    obj->dirty=0;
    return 0;
}
static D limit(H self,U* out) { *out=8; return 0; }
static const PersistTable methods={query,retain,release,get_id,dirty,load,save,limit};
static D get_factory(H self,IdRef id,H* out) {
    *out=0;
    if (!same_id(id,&ifactory) && !same_id(id,&iunknown)) return NO_INTERFACE;
    *out=self;
    ++factory_refs;
    return 0;
}
static D insert(H self) { return ++factory_refs; }
static D drop(H self) { return --factory_refs; }
static D create(H self,H outer,IdRef id,H* out) {
    *out=0;
    if (outer) return NO_AGGREGATION;
    if (!same_id(id,&persist_id)) return NO_INTERFACE;
    Object* obj=CoTaskMemAlloc(sizeof(Object));
    if (!obj) return 0x8007000eu;
    *obj=(Object){&methods,1,0,0};
    ++created;
    *out=obj;
    return 0;
}
static D lock(H self,int on) { return 0; }
static const FactoryTable table={get_factory,insert,drop,create,lock};
static Factory factory={&table};
static D short_write(H self,const void* bytes,D count,D* done) { *done=count-1; return 0; }
static D short_read(H self,void* bytes,D count,D* done) { *done=1; return 0; }
static const StreamTable broken_table={.read=short_read,.write=short_write};
static Stream broken={&broken_table};

D entry(void) {
    CHECK(!CoInitializeEx(0,0));
    D cookie=0;
    CHECK(!CoRegisterClassObject(&outer_id,&factory,1,1,&cookie) && cookie && factory_refs==2);
    Stream* stream;
    CHECK(!CreateStreamOnHGlobal(0,1,&stream));
    Object sender={&methods,1,value,1};
    CHECK(!OleSaveToStream(&sender,stream) && !sender.dirty && saves==1 && sender.refs==1);
    H memory;
    CHECK(!GetHGlobalFromStream(stream,&memory) && GlobalSize(memory)==24);
    H bytes=GlobalLock(memory);
    D count;
    CHECK(bytes && WriteFile(GetStdHandle((D)-11),bytes,24,&count,0) && count==24);
    GlobalUnlock(memory);
    Id clsid;
    CHECK(!stream->v->seek(stream,0,0,0) && !ReadClassStm(stream,&clsid) && same_id(&clsid,&outer_id));
    H result=(H)1;
    CHECK(!stream->v->seek(stream,0,0,0) && !OleLoadFromStream(stream,&service_id,&result));
    Object* loaded=result;
    CHECK(loaded && loaded->refs==1 && loaded->value==value && loaded->v->dirty(loaded)==1);
    CHECK(!loaded->v->release(loaded) && created==1 && destroyed==1 && loads==1);
    CHECK(!stream->v->seek(stream,0,0,0));
    CHECK(OleLoadFromStream(stream,&unknown_id,&result)==NO_INTERFACE && !result);
    CHECK(created==destroyed && created==2 && factory_refs==2);
    H* page=VirtualAlloc(0,4096,0x3000,4);
    CHECK(page && !stream->v->seek(stream,0,0,0));
    revoke_page=page;
    CHECK(OleLoadFromStream(stream,&service_id,page)==BAD_POINTER && !revoke_page);
    CHECK(created==destroyed && created==3 && VirtualFree(page,0,0x8000));
    CHECK(!stream->v->size(stream,17) && !stream->v->seek(stream,0,0,0));
    CHECK(OleLoadFromStream(stream,&service_id,&result)==0x8003001eu && !result);
    CHECK(created==destroyed && created==4 && factory_refs==2);
    CHECK(!stream->v->size(stream,7) && !stream->v->seek(stream,0,0,0));
    CHECK(FAILED(OleLoadFromStream(stream,&service_id,&result)) && !result && created==4);
    CHECK(!stream->v->seek(stream,0,0,0) && !WriteClassStm(stream,&null_id));
    result=(H)1;
    CHECK(!stream->v->seek(stream,0,0,0) && !OleLoadFromStream(stream,&service_id,&result) && !result);
    CHECK(!stream->v->seek(stream,0,0,0) && !WriteClassStm(stream,&missing_id));
    CHECK(!stream->v->seek(stream,0,0,0) && OleLoadFromStream(stream,&service_id,&result)==NO_REGISTRATION);
    CHECK(!result && created==4);
    CHECK(!stream->v->seek(stream,0,0,0) && !stream->v->size(stream,0));
    save_mode=1;
    CHECK(OleSaveToStream(&sender,stream)==0x80004005u && saves==1 && !GlobalSize(memory));
    save_mode=2;
    CHECK(OleSaveToStream(&sender,stream)==0x80030103u && saves==2 && GlobalSize(memory)==16);
    CHECK(FAILED(WriteClassStm(&broken,&outer_id)) && FAILED(ReadClassStm(&broken,&clsid)));
    CHECK(FAILED(ReadClassStm(0,&clsid)) && FAILED(WriteClassStm(stream,0)));
    CHECK(FAILED(OleSaveToStream(0,stream)) && FAILED(OleLoadFromStream(stream,&service_id,0)));
    CHECK(!stream->v->release(stream) && !GlobalLock(memory));
    CHECK(!CoRevokeClassObject(cookie) && factory_refs==1 && sender.refs==1);
    CoUninitialize();
    return 0;
}
