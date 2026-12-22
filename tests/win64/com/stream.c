#include "stream.h"

typedef struct { D kind; H value, release; } Medium;
API void ReleaseStgMedium(Medium*);
API H VirtualAlloc(H,U,D,D);
API int VirtualProtect(H,U,D,D*);
API int VirtualFree(H,U,D);
static const B initial[6]={0xaa,0x55,0xbb,0x66,0xcc,0x77};
static const B expected[12]={0xaa,0x55,0xff,0xee,0xcc,0x77,0,0,0,0,0x81,0xdb};
static int equal(const B* a,const B* b,D count) {
    for (D i=0;i<count;++i) if (a[i]!=b[i]) return 0;
    return 1;
}

// A guest-supplied IStream::Write. Call back into the original stream from
// the guest to require lock-free dispatch around the method invocation.
typedef struct {
    const StreamTable *v;
    Stream *source;
    D mode,consumed,calls;
} Receiver;
static D receive(H self,const void* bytes,D count,D* written) {
    Receiver* receiver=self;
    Stream* other=receiver->source;
    H memory;
    U position;
    if (!written || GetHGlobalFromStream(other,&memory) || !memory ||
        other->v->seek(other,0,1,&position) || position!=receiver->consumed+count)
        return 0x80004005u;
    if (!receiver->consumed && (count<12 || !equal(bytes,expected,12))) return 0x80004005u;
    receiver->consumed+=count;
    ++receiver->calls;
    *written=receiver->mode==1 || receiver->mode==2 ? count-1 : count;
    if (receiver->mode==2) return 0x80030070u;
    if (receiver->mode==3) {
        if (other->v->release(other) || GlobalSize(memory)<12) return 0x80004005u;
    }
    return 0;
}
static const StreamTable sink={.write=receive};

D entry(void) {
    CHECK(!CoInitializeEx(0,0));
    Stream* s=(Stream*)1;
    CHECK(FAILED(CreateStreamOnHGlobal((H)0x44444444,1,&s)) && !s);
    CHECK(FAILED(CreateStreamOnHGlobal(0,1,0)));
    H memory=GlobalAlloc(2,6);
    B* raw=GlobalLock(memory);
    CHECK(memory && raw && (H)raw!=memory);
    for (D i=0;i<6;++i) raw[i]=initial[i];
    GlobalUnlock(memory);
    CHECK(FAILED(CreateStreamOnHGlobal(memory,1,(Stream**)0x42)) && GlobalSize(memory)==6);
    CHECK(!CreateStreamOnHGlobal(memory,0,&s) && s && s->v);
    H same=0;
    CHECK(!GetHGlobalFromStream(s,&same) && same==memory);
    CHECK(FAILED(GetHGlobalFromStream((H)&sink,&same)) && !same);
    CHECK(FAILED(GetHGlobalFromStream(s,0)));
    CHECK(!s->v->query(s,&istream,&same) && same==s);
    CHECK(s->v->release(s)>0);
    CHECK(!s->v->query(s,&isequential,&same) && same==s);
    CHECK(s->v->release(s)>0);
    CHECK(!s->v->query(s,&iunknown,&same) && same==s);
    CHECK(s->v->release(s)>0);
    CHECK(s->v->query(s,&unknown_id,&same)==NO_INTERFACE && !same);
    CHECK(s->v->retain(s)>1 && s->v->release(s)>0);
    Stat stat;
    CHECK(!s->v->stat(s,&stat,0) && !stat.name && stat.type==2 && stat.size==6 && !stat.locks && stat.mode==2);
    CHECK(s->v->stat(s,0,0)==STG_INVALID_POINTER && FAILED(s->v->stat(s,&stat,3)));
    CHECK(FAILED(s->v->lock(s,0,6,1)) && FAILED(s->v->unlock(s,0,6,1)));
    CHECK(!s->v->commit(s,0) && !s->v->revert(s));
    D count=0;
    B bytes[18];
    U position;
    CHECK(!s->v->read(s,bytes,2,&count) && count==2 && equal(bytes,initial,2));
    Stream* clone=0;
    CHECK(!s->v->clone(s,&clone) && clone && clone!=s);
    CHECK(!clone->v->seek(clone,0,1,&position) && position==2);
    CHECK(!clone->v->write(clone,expected+2,2,&count) && count==2);
    CHECK(!s->v->read(s,bytes,2,0) && equal(bytes,expected+2,2));
    CHECK(s->v->seek(s,-5,1,0)==SEEK_ERROR && s->v->seek(s,0,3,0)==SEEK_ERROR);
    CHECK(!s->v->seek(s,0,1,&position) && position==4);
    CHECK(s->v->write(s,0,1,&count)==STG_INVALID_POINTER);
    CHECK(s->v->read(s,(H)0x42,1,&count)==STG_INVALID_POINTER);
    CHECK(s->v->seek(s,0,0,(U*)0x42)==STG_INVALID_POINTER);
    CHECK(!s->v->seek(s,0,1,&position) && position==4);
    D old;
    B* pages=VirtualAlloc(0,8192,0x3000,4);
    CHECK(pages && VirtualProtect(pages+4096,4096,1,&old));
    pages[4095]=0xde;
    CHECK(s->v->read(s,pages+4095,2,&count)==STG_INVALID_POINTER && !count && pages[4095]==0xde);
    CHECK(s->v->write(s,pages+4095,8,&count)==STG_INVALID_POINTER && !count);
    CHECK(!s->v->seek(s,0,1,&position) && position==4 && GlobalSize(memory)==6);
    CHECK(VirtualFree(pages,0,0x8000));
    // Positions have 32 bits, distances 31 and a sign.
    CHECK(s->v->seek(s,-1,0,&position)==SEEK_ERROR && position==4);
    CHECK(!s->v->seek(s,0x7fffffff,0,0) && !s->v->seek(s,0x7fffffff,1,0) && !s->v->seek(s,1,1,&position));
    CHECK(position==0xffffffffull);
    CHECK(s->v->seek(s,1,1,0)==SEEK_ERROR && FAILED(s->v->write(s,initial,1,0)));
    CHECK(!s->v->seek(s,4,2,&position) && position==10);
    CHECK(!s->v->write(s,expected+10,2,0) && GlobalSize(memory)==12);
    CHECK(!clone->v->seek(clone,-12,2,0));
    CHECK(clone->v->read(clone,bytes,18,&count)==0 && count==12 && equal(bytes,expected,12));
    // At EOF the HGLOBAL stream returns S_OK and zero bytes. SHCreateMemStream
    // reports S_FALSE for this same request (tested in shell_stream.c).
    CHECK(!clone->v->read(clone,bytes,1,&count) && !count);
    CHECK(!clone->v->read(clone,bytes,0,&count) && !count);
    CHECK(!clone->v->size(clone,5) && GlobalSize(memory)==5);
    CHECK(!s->v->seek(s,0,1,&position) && position==12);
    CHECK(!s->v->seek(s,5,0,0) && !s->v->write(s,expected+5,7,0));
    CHECK(!clone->v->size(clone,0xffffffff0000000cull) && GlobalSize(memory)==12);
    CHECK(!s->v->release(s));

    // Copy into another native-backed IStream through its guest vtable.
    Stream* other=0;
    U read=0,written=0;
    CHECK(!CreateStreamOnHGlobal(0,1,&other));
    H owned=0;
    CHECK(!GetHGlobalFromStream(other,&owned) && owned && !GlobalSize(owned));
    CHECK(!clone->v->seek(clone,0,0,0) && !clone->v->copy(clone,other,12,&read,&written));
    CHECK(read==12 && written==12 && GlobalSize(owned)==12);
    CHECK(!other->v->seek(other,0,0,0) && !other->v->read(other,bytes,12,&count));
    CHECK(count==12 && equal(bytes,expected,12));
    CHECK(!other->v->clone(other,&s));
    Medium medium={4,other,0};
    ReleaseStgMedium(&medium);
    CHECK(!medium.kind && GlobalSize(owned)==12 && !s->v->release(s));
    CHECK(!GlobalLock(owned));

    Receiver receiver={&sink,clone,0,0,0};
    CHECK(!clone->v->size(clone,135000));
    CHECK(!clone->v->seek(clone,0,0,0));
    CHECK(!clone->v->copy(clone,&receiver,135000,&read,&written));
    CHECK(read==135000 && written==135000 && receiver.consumed==135000 && receiver.calls);
    for (D mode=1;mode<=2;++mode) {
        receiver.mode=mode;
        receiver.consumed=0;
        CHECK(!clone->v->seek(clone,0,0,0));
        D hr=clone->v->copy(clone,&receiver,12,&read,&written);
        CHECK(hr==(mode==1 ? 0u : 0x80030070u));
        CHECK(read==12 && written==11);
    }
    CHECK(!clone->v->size(clone,12) && !clone->v->release(clone));
    raw=GlobalLock(memory);
    CHECK(raw && GlobalSize(memory)==12 && equal(raw,expected,12));
    CHECK(WriteFile(GetStdHandle((D)-11),raw,12,&count,0) && count==12);
    GlobalUnlock(memory);
    CHECK(!GlobalFree(memory));
    CHECK(!CreateStreamOnHGlobal(0,1,&s) && !GetHGlobalFromStream(s,&owned));
    CHECK(!s->v->write(s,expected,12,0) && !s->v->seek(s,0,0,0));
    Receiver dropping={&sink,s,3,0,0};
    CHECK(!s->v->copy(s,&dropping,12,0,0) && dropping.consumed==12 && !GlobalLock(owned));
    CHECK(!CreateStreamOnHGlobal(0,0,&s) && !GetHGlobalFromStream(s,&memory));
    CHECK(!s->v->write(s,initial,6,0) && !s->v->release(s));
    CHECK(GlobalSize(memory)==6 && !GlobalFree(memory));
    CoUninitialize();
    return 0;
}
